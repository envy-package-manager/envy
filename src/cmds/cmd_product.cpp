#include "cmd_product.h"

#include "activation.h"
#include "blake3_util.h"
#include "cli.h"
#include "cmd_install.h"
#include "deploy.h"
#include "engine.h"
#include "env_ops.h"
#include "manifest.h"
#include "phases/phase_check.h"
#include "pkg.h"
#include "pkg_cfg.h"
#include "pkg_key.h"
#include "pkg_phase.h"
#include "platform.h"
#include "product_expand.h"
#include "product_util.h"
#include "reexec.h"
#include "shell.h"
#include "tui.h"
#include "util.h"

#include "cli_parse.h"
#include "picojson.h"

#include <algorithm>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <optional>
#include <ranges>
#include <sstream>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace envy {

cli_cmd &cmd_product::register_cli(cli_cmd &app, cfg &c) {
  auto &sub{ app.sub("product",
                     "Query product value or list all products from manifest") };
  sub.pos("product", c.product_name, "Product name (omit to list all)");
  sub.pos("args", c.args, "Arguments for the product, after --run's '--'");
  sub.opt("--manifest", c.manifest_path, "Path to envy.lua manifest");
  auto const json{ sub.flag("--json", c.json, "Output as JSON (to stdout)") };
  sub.flag("--run", c.run, "Run the product in the project's activated environment")
      .excludes(json);
  sub.finalize(
      [](void *p) -> char const * {
        auto const &sel{ *static_cast<cfg const *>(p) };
        if (sel.run && sel.product_name.empty()) { return "--run needs a product name"; }
        if (!sel.run && !sel.args.empty()) { return "product arguments need --run"; }
        return nullptr;
      },
      &c);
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

// The provider of `name` in the graph `eng` resolved, its closure installed.
pkg *install_provider(engine &eng, std::string const &name) {
  pkg *const provider{ eng.find_product_provider(name) };
  if (!provider) {
    throw_runtime_error(
        { "product: '", name, "' has no provider in resolved dependency graph" });
  }
  eng.extend_dependencies_to_completion(provider);
  eng.wait_for_completion(provider->key);
  return provider;
}

// The program a product runs: an absolute path as is (every cache-managed path); a
// relative one anchors at the project root, where SETUP runs; a bare name is searched on
// `path_list` from the cwd the tool inherits. `supplier` is the product whose value or
// command put it there. UTF-8 in and out.
std::string resolve_program(std::string const &value,
                            std::string const &supplier,
                            activation_anchor const &anchor,
                            envy_meta const &meta,
                            std::string const *path_list) {
  std::filesystem::path const named{ util_path_from_utf8(value) };
  if (named.has_parent_path()) {
    return named.is_absolute() ? value : util_path_to_utf8(anchor.root / named);
  }
  std::error_code ec;
  auto const bin{ meta.bin ? std::filesystem::canonical(anchor.root / *meta.bin, ec)
                           : std::filesystem::path{} };
  auto const found{ product_util_find_program(value,
                                              supplier,
                                              path_list ? *path_list : std::string{},
                                              std::filesystem::current_path(),
                                              bin.empty() || ec ? nullptr : &bin) };
  if (!found) {
    throw_runtime_error(
        { "product: '", supplier, "' runs '", value, "', not found on PATH" });
  }
  return *found;
}

// The tool as `--run` execs it: the product rendered, its program resolved in the
// project's activation -- the one built here from the same engine.
struct tool_plan {
  std::vector<std::string> argv;  // UTF-8, as shell_exec reads it
  shell_env_t live;
  shell_env_t to;
};

tool_plan plan_tool(engine &eng,
                    manifest const &m,
                    pkg *provider,
                    std::string const &name) {
  shell_env_t live{ shell_getenv() };
  auto const anchor{ activation_anchor_read(eng.cache_root(), m.manifest_path) };
  shell_env_t to{ activation_for_tool(eng, m, anchor, live, provider) };
  std::string program;
  auto argv{ product_util_run_argv(provider, name, anchor.root, &program) };
  argv.front() =
      resolve_program(argv.front(), program, anchor, m.meta, env_get(to, "PATH"));
  return { .argv = std::move(argv), .live = std::move(live), .to = std::move(to) };
}

// The phase whose PATH found this project's script (kEnvPhase, from pkg_env_for_phase).
struct calling_phase {
  std::filesystem::path bin;
  std::filesystem::path manifest;
  std::string pkg;
  pkg_phase phase;
  std::filesystem::path root;
  std::vector<std::string> roots;  // what its command resolved: the same weak providers
  std::string hash;                // pkg_cache_hash of `pkg` there
};

// None under `--manifest`, or unless kEnvPhase names this script's bin dir: another run's.
std::optional<calling_phase> calling_phase_of(cmd_product::cfg const &cfg,
                                              shell_env_t const &live) {
  std::string const *const raw{ env_get(live, kEnvPhase) };
  if (!raw || !cfg.project_dir || cfg.manifest_path) { return std::nullopt; }
  picojson::value at;
  if (!picojson::parse(at, *raw).empty() || !at.is<picojson::object>()) {
    return std::nullopt;
  }
  auto const text{ [&](char const *key) {
    auto const &v{ at.get(key) };
    return v.is<std::string>() ? v.get<std::string>() : std::string{};
  } };
  std::filesystem::path const bin{ util_path_from_utf8(text("bin")) };
  std::error_code ec;
  if (bin.empty() || !std::filesystem::equivalent(bin, *cfg.project_dir, ec)) {
    return std::nullopt;
  }
  auto const phase{ pkg_phase_parse(text("phase")) };
  if (!phase || !at.get("roots").is<picojson::array>()) {
    throw_runtime_error({ "product: unreadable ", kEnvPhase, ": ", *raw });
  }
  std::vector<std::string> roots;
  for (auto const &r : at.get("roots").get<picojson::array>()) {
    roots.push_back(r.to_str());
  }
  return calling_phase{ .bin = bin,
                        .manifest = util_path_from_utf8(text("manifest")),
                        .pkg = text("pkg"),
                        .phase = *phase,
                        .root = util_path_from_utf8(text("root")),
                        .roots = std::move(roots),
                        .hash = text("hash") };
}

// The tool as that phase runs it, in the caller's env and cwd; nothing installs, so a
// package mid-build runs its own products without re-entering its lock. A name the phase
// may not run is whatever PATH holds past the bin dir, as if the script weren't there.
tool_plan plan_phase_tool(engine &eng,
                          calling_phase const &at,
                          std::string const &name,
                          shell_env_t live) {
  pkg *const p{ eng.find_exact(pkg_key{ at.pkg }) };
  if (!p || pkg_cache_hash(*p) != at.hash) {
    throw_runtime_error({ "product: ",
                          at.manifest,
                          " no longer resolves '",
                          at.pkg,
                          "' as its build did" });
  }
  std::string const path{ [&] {
    std::string const *const v{ env_get(live, "PATH") };
    return v ? *v : std::string{};
  }() };
  std::error_code ec;
  auto const cwd{ std::filesystem::current_path(ec) };
  auto argv{ [&] {
    if (auto own{ product_phase_argv(p, at.phase, name, at.root, path, cwd) }) {
      return std::move(*own);
    }
    auto found{ product_util_find_program(name, name, path, cwd, &at.bin) };
    return std::vector<std::string>{ found ? std::move(*found) : name };
  }() };
  if (!util_path_from_utf8(argv.front()).has_parent_path()) {  // bare: this script again
    throw_runtime_error({ "product: '", argv.front(), "' not found on PATH" });
  }
  return { .argv = std::move(argv), .live = live, .to = std::move(live) };
}

// `envy install` as typed here, env defaults and all, anchored where this run is.
cmd_install::cfg install_cfg_of(cmd_product::cfg const &cfg) {
  std::string a0{ "envy" }, a1{ "install" };
  char *argv[]{ a0.data(), a1.data(), nullptr };
  auto parsed{ cli_parse(2, argv) };
  if (!parsed.cmd_cfg) {  // an env default `envy install` would refuse too
    throw_runtime_error({ "INSTALL_ON_RUN: cannot install before '",
                          cfg.product_name,
                          "': ",
                          parsed.cli_output });
  }
  auto install{ std::get<cmd_install::cfg>(std::move(*parsed.cmd_cfg)) };
  install.project_dir = cfg.project_dir;
  install.manifest_path = cfg.manifest_path;
  return install;
}

// kEnvRunInstalled's value: "<digest of the manifest's bytes> <manifest>". A tool that
// outlives an edit to it -- a shell or an IDE a listed product started -- installs again.
constexpr size_t kRunMarkerDigest{ 16 };
std::string run_installed_marker(manifest const &m) {
  auto const bytes{ util_read_file_or_empty(m.manifest_path) };
  auto const digest{ blake3_hash(bytes.data(), bytes.size()) };
  return util_bytes_to_hex(digest.data(), kRunMarkerDigest / 2) + " " +
         util_path_to_utf8(m.manifest_path);
}

// A tool of this manifest's own INSTALL_ON_RUN run called us, the manifest unchanged
// since: its install stands.
bool installed_by_caller(shell_env_t const &live, manifest const &m) {
  std::string const *const by{ env_get(live, kEnvRunInstalled) };
  if (!by || by->size() <= kRunMarkerDigest + 1) { return false; }
  std::string const mine{ run_installed_marker(m) };
  std::error_code ec;
  return by->compare(0, kRunMarkerDigest + 1, mine, 0, kRunMarkerDigest + 1) == 0 &&
         std::filesystem::equivalent(util_path_from_utf8(by->substr(kRunMarkerDigest + 1)),
                                     m.manifest_path,
                                     ec);
}

// Install the provider's closure, then plan the tool from that same engine: one graph.
// Host packages only, as install and activate resolve. Under a phase, that phase's roots.
// INSTALL_ON_RUN puts all of `envy install` first, outside a phase or a run that did it.
exec_request plan_run(cmd_product::cfg const &cfg,
                      std::optional<std::filesystem::path> const &cli_cache_root) {
  shell_env_t live{ shell_getenv() };
  auto const at{ calling_phase_of(cfg, live) };
  auto const manifest_path{ at ? std::optional{ at->manifest } : cfg.manifest_path };
  auto const [m, c]{ cmd_startup_load("product",
                                      manifest_path,
                                      cli_cache_root,
                                      false,
                                      cfg.project_dir,
                                      cmd_load::MUTATE) };
  bool const install_first{ !at &&
                            std::ranges::find(m->install_on_run, cfg.product_name) !=
                                m->install_on_run.end() };
  // Not while another install of it runs: a phase of that install may be our caller.
  bool const installed{ install_first &&
                        (installed_by_caller(live, *m) ||
                         install_project(install_cfg_of(cfg), *m, *c, true)) };
  engine eng{ *c, m.get() };
  eng.set_quiet_idle_outcomes(true);  // a cache hit is no news on the tool's stderr
  auto plan{ [&] {
    if (at) {
      std::vector<pkg_cfg const *> roots;
      for (auto const *cfg_entry : m->packages) {
        if (std::ranges::find(at->roots, pkg_key{ *cfg_entry }.canonical()) !=
            at->roots.end()) {
          roots.push_back(cfg_entry);
        }
      }
      eng.resolve_graph(roots);
      return plan_phase_tool(eng, *at, cfg.product_name, std::move(live));
    }
    eng.resolve_graph(
        engine_filter_host_platform({ m->packages.begin(), m->packages.end() }));
    deploy_refresh(eng);
    return plan_tool(eng, *m, install_provider(eng, cfg.product_name), cfg.product_name);
  }() };
  for (auto const &arg : cfg.args) {  // main's argv is the native encoding
    plan.argv.push_back(util_path_to_utf8(std::filesystem::path{ arg }));
  }
  if (installed) { env_put(plan.to, kEnvRunInstalled, run_installed_marker(*m)); }
  return { .argv = std::move(plan.argv),
           .from = std::move(plan.live),
           .to = std::move(plan.to) };
}

}  // namespace

// The tool owns stdout: anything envy or a spec's Lua prints meanwhile goes to stderr.
// main runs the request once the tui is down.
void cmd_product::run() const {
  auto request{ [&] {
    stdout_to_stderr redirect;
    try {
      auto r{ plan_run(cfg_, cli_cache_root_) };
      tui::flush();  // queued lines land while stderr stands in for stdout
      redirect.restore();
      return r;
    } catch (reexec_request const &) {
      redirect.restore();  // the pinned envy prints the tool's stdout itself
      throw;
    }
  }() };
  throw std::move(request);
}

void cmd_product::execute() {
  if (cfg_.run) {
    run();
    return;
  }

  auto const [m, c]{ cmd_startup_load(
      "product",
      cfg_.manifest_path,
      cli_cache_root_,
      false,
      cfg_.project_dir,
      cfg_.product_name.empty() ? cmd_load::QUERY : cmd_load::MUTATE) };
  engine eng{ *c, m.get() };
  eng.set_quiet_idle_outcomes(true);  // `$(envy product x)` wants the value, not news
  eng.resolve_graph({ m->packages.begin(), m->packages.end() });

  if (cfg_.product_name.empty()) {
    if (cfg_.json) {
      print_products_json(eng);
    } else {
      print_products_aligned(eng);
    }
    return;
  }
  deploy_refresh(eng);

  // A path product prints as is; a command as `--run` would exec it, quoted for the
  // platform's shell.
  pkg *const provider{ install_provider(eng, cfg_.product_name) };
  std::string const rendered_value{
    product_util_is_command(provider, cfg_.product_name)
        ? shell_quote_argv(plan_tool(eng, *m, provider, cfg_.product_name).argv,
                           kShellPlatformDefault)
        : product_util_run_argv(provider, cfg_.product_name, eng.project_root()).front()
  };
  tui::print_stdout("%s\n", rendered_value.c_str());
}

}  // namespace envy
