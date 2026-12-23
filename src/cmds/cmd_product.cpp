#include "cmd_product.h"

#include "cli_parse.h"
#include "deploy.h"
#include "engine.h"
#include "manifest.h"
#include "pkg.h"
#include "pkg_key.h"
#include "platform.h"
#include "product_run.h"
#include "product_util.h"
#include "shell.h"
#include "tui.h"
#include "util.h"

#include "picojson.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_set>
#include <variant>
#include <vector>

namespace envy {

cli_cmd &cmd_product::register_cli(cli_cmd &app, cfg &c) {
  auto &sub{ app.sub("product",
                     "Query product value or list all products from manifest") };
  sub.pos("product", c.product_name, "Product name (omit to list all)");
  sub.opt("--manifest", c.manifest_path, "Path to envy.lua manifest");
  sub.flag("--json", c.json, "Output as JSON (to stdout)");
  return sub;
}

cmd_product::cmd_product(cfg cfg,
                         std::optional<std::filesystem::path> const &cli_cache_root)
    : cfg_{ std::move(cfg) }, cli_cache_root_{ cli_cache_root } {}

namespace {

// One row of a listing: a product name once, from this host's graph if it provides it.
struct listed_product {
  product_info info;
  pkg *provider;
  bool runs;  // on this host: a foreign graph's command was never checked, nor may be here
};

// Calls `row` for each, while the engine holding its provider lives.
void visit_products(engine &host,
                    cache &c,
                    manifest const &m,
                    function_ref<void(listed_product const &)> row) {
  std::unordered_set<std::string> seen;
  auto const visit{ [&](engine &eng) {
    std::vector<listed_product> rows;
    for (auto &p : eng.collect_all_products()) {
      bool const runs{ &eng == &host &&
                       util_platform_matches(p.platforms, platform::host()) };
      pkg *const provider{ eng.find_exact(pkg_key{ p.provider_canonical }) };
      rows.push_back({ std::move(p), provider, runs });
    }
    for (bool const runs : { true, false }) {
      for (auto const &r : rows) {
        if (r.runs == runs && seen.insert(r.info.product_name).second) { row(r); }
      }
    }
  } };
  visit(host);
  engine_visit_foreign(c, m, engine_foreign_platforms(m), false, visit);
}

// A path product is a string; a command is its argv, ready to exec without re-parsing --
// or null off its platforms, where validation never checked what it names.
void print_products_json(engine &eng, cache &c, manifest const &m) {
  picojson::object obj;
  visit_products(eng, c, m, [&](listed_product const &p) {
    obj[p.info.product_name] = [&] {
      bool const command{ !std::holds_alternative<std::string>(p.info.value) };
      if (command && !p.runs) { return picojson::value{}; }
      auto argv{
        product_util_predict_argv(p.provider, p.info.product_name, eng.project_root())
      };
      if (!command) { return picojson::value(std::move(argv.front())); }
      picojson::array arr;
      for (auto &arg : argv) { arr.emplace_back(std::move(arg)); }
      return picojson::value(std::move(arr));
    }();
  });

  std::string const output{ picojson::value(obj).serialize(true) };
  tui::print_stdout("%s", output.c_str());
}

// A command lists as declared, placeholders and all: a table as written, a function's
// result at the predicted path -- "(function)" off its platforms, where nothing called it.
std::string listed_value(listed_product const &p,
                         std::filesystem::path const &project_root) {
  auto const join{ [](std::vector<std::string> const &argv) {
    std::string v;
    for (auto const &arg : argv) { v += (v.empty() ? "" : " ") + arg; }
    return v;
  } };
  return envy::visit(match{ [](std::string const &path) { return path; },
                            [&](std::vector<std::string> const &argv) {
                              return join(argv);
                            },
                            [&](product_command_fn) {
                              return p.runs ? join(product_util_predict_function(
                                                  p.provider,
                                                  p.info.product_name,
                                                  project_root))
                                            : std::string{ "(function)" };
                            } },
                     p.info.value);
}

void print_products_aligned(engine &eng, cache &c, manifest const &m) {
  struct row {
    std::string name;
    std::string value;
    std::string provider;
  };
  std::vector<row> rows;
  visit_products(eng, c, m, [&](listed_product const &p) {
    rows.push_back({ p.info.product_name,
                     listed_value(p, eng.project_root()),
                     p.info.provider_canonical +
                         (p.info.type == pkg_type::USER_MANAGED ? " (user-managed)" : "") });
  });
  if (rows.empty()) {
    tui::info("No products defined");
    return;
  }
  util_sort(rows, [](row const &a, row const &b) { return a.name < b.name; });

  std::size_t max_product{ 0 };
  std::size_t max_value{ 0 };
  for (auto const &r : rows) {
    max_product = std::max(max_product, r.name.size());
    max_value = std::max(max_value, r.value.size());
  }
  for (auto const &r : rows) {
    tui::info("%-*s  %-*s  %s",
              static_cast<int>(max_product),
              r.name.c_str(),
              static_cast<int>(max_value),
              r.value.c_str(),
              r.provider.c_str());
  }
}

}  // namespace

void cmd_product::execute() {
  auto const [m, c]{ cmd_startup_load(
      "product",
      cfg_.manifest_path,
      cli_cache_root_,
      false,
      cfg_.project_dir,
      cfg_.product_name.empty() ? cmd_load::QUERY : cmd_load::MUTATE) };
  engine eng{ *c, m.get() };
  eng.set_quiet_idle_outcomes(true);  // `$(envy product x)` wants the value, not news
  eng.resolve_graph(  // what `envy bin --product` runs
      engine_filter_host_platform({ m->packages.begin(), m->packages.end() }));

  if (cfg_.product_name.empty()) {
    if (cfg_.json) {
      print_products_json(eng, *c, *m);
    } else {
      print_products_aligned(eng, *c, *m);
    }
    return;
  }
  deploy_refresh(eng);

  // A path product prints as is; a command as `envy bin --product` would exec it, quoted
  // for the platform's shell.
  pkg *const provider{ eng.find_product_provider(cfg_.product_name) };
  if (!provider) {
    throw_runtime_error({ "product: no package on this host provides '",
                          cfg_.product_name,
                          "'",
                          product_run_command_hint(*m, cfg_.product_name) });
  }
  product_run_install(eng, { provider });
  std::string const rendered_value{
    product_util_is_command(provider, cfg_.product_name)
        ? shell_quote_argv(
              product_run_plan(eng, *m, provider, cfg_.product_name, "product").argv,
              kShellPlatformDefault)
        : product_util_run_argv(provider, cfg_.product_name, eng.project_root()).front()
  };
  tui::print_stdout("%s\n", rendered_value.c_str());
}

}  // namespace envy