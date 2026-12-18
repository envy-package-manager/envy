#include "cmd_product.h"

#include "cli_parse.h"
#include "deploy.h"
#include "engine.h"
#include "manifest.h"
#include "pkg.h"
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
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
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

bool runs_here(product_info const &p) {
  return util_platform_matches(p.platforms, platform::os_name(), platform::arch_name());
}

// A path product is a string; a command is its argv, ready to exec without re-parsing --
// or null off its platforms, where validation never checked what it names.
void print_products_json(engine &eng) {
  auto const products{ eng.collect_all_products() };

  picojson::object obj;
  for (auto const &pi : products) {
    obj[pi.product_name] = [&] {
      bool const command{ !std::holds_alternative<std::string>(pi.value) };
      if (command && !runs_here(pi)) { return picojson::value{}; }
      auto argv{ product_util_predict_argv(eng.find_product_provider(pi.product_name),
                                           pi.product_name,
                                           eng.project_root()) };
      if (!command) { return picojson::value(std::move(argv.front())); }
      picojson::array arr;
      for (auto &arg : argv) { arr.emplace_back(std::move(arg)); }
      return picojson::value(std::move(arr));
    }();
  }

  std::string const output{ picojson::value(obj).serialize(true) };
  tui::print_stdout("%s", output.c_str());
}

// A command lists as declared, placeholders and all: a table as written, a function's
// result at the predicted path -- "(function)" off its platforms, where nothing called it.
std::string listed_value(engine &eng, product_info const &p) {
  auto const join{ [](std::vector<std::string> const &argv) {
    std::string v;
    for (auto const &arg : argv) { v += (v.empty() ? "" : " ") + arg; }
    return v;
  } };
  return envy::visit(
      match{ [](std::string const &path) { return path; },
             [&](std::vector<std::string> const &argv) { return join(argv); },
             [&](product_command_fn) {
               return runs_here(p) ? join(product_util_predict_function(
                                         eng.find_product_provider(p.product_name),
                                         p.product_name,
                                         eng.project_root()))
                                   : std::string{ "(function)" };
             } },
      p.value);
}

void print_products_aligned(engine &eng) {
  auto const products{ eng.collect_all_products() };
  if (products.empty()) {
    tui::info("No products defined");
    return;
  }

  auto const values{ [&] {
    std::vector<std::string> out;
    out.reserve(products.size());
    for (auto const &p : products) { out.push_back(listed_value(eng, p)); }
    return out;
  }() };
  std::size_t max_product{ 0 };
  std::size_t max_value{ 0 };
  for (std::size_t i{ 0 }; i < products.size(); ++i) {
    max_product = std::max(max_product, products[i].product_name.size());
    max_value = std::max(max_value, values[i].size());
  }

  // Print aligned rows
  for (size_t i{ 0 }; i < products.size(); ++i) {
    auto const &p{ products[i] };
    std::string const user_managed_marker{ p.type == pkg_type::USER_MANAGED
                                               ? " (user-managed)"
                                               : "" };
    std::ostringstream oss;
    oss << std::left << std::setw(max_product) << p.product_name << "  "
        << std::setw(max_value) << values[i] << "  " << p.provider_canonical
        << user_managed_marker;
    tui::info("%s", oss.str().c_str());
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
  std::vector<pkg_cfg const *> const all{ m->packages.begin(), m->packages.end() };

  if (cfg_.product_name.empty()) {
    eng.resolve_graph(all);
    if (cfg_.json) {
      print_products_json(eng);
    } else {
      print_products_aligned(eng);
    }
    return;
  }
  eng.resolve_graph(engine_filter_host_platform(all));  // what `envy bin --product` runs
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