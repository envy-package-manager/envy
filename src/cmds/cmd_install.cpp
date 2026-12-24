#include "cmd_install.h"

#include "activation.h"
#include "cache.h"
#include "deploy.h"
#include "engine.h"
#include "env_ops.h"
#include "luarc.h"
#include "manifest.h"
#include "pkg_state.h"
#include "product_expand.h"
#include "product_util.h"
#include "run_chain.h"
#include "shell.h"
#include "tui.h"
#include "util.h"

#include "cli_parse.h"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace envy {

namespace fs = std::filesystem;

cli_cmd &cmd_install::register_cli(cli_cmd &app, cfg &c) {
  auto &sub{ app.sub("install", "Install packages and deploy product scripts") };
  auto const queries{
    sub.pos("queries", c.queries, "Package queries to install (install all if omitted)")
  };
  auto const manifest_opt{
    sub.opt("--manifest", c.manifest_path, "Path to envy.lua manifest")
  };
  sub.flag("--subproject", c.subproject, "Use nearest manifest instead of walking to root")
      .excludes(manifest_opt);
  sub.flag("--sync-only", c.sync_only, "Stamp the bin dir; install only what specs need")
      .excludes(queries);  // pruning stale scripts needs the whole graph
  sub.flag("--ignore-depot", c.ignore_depot, "Ignore package depot; rebuild from source")
      .envname("ENVY_IGNORE_DEPOT");
  return sub;
}

cmd_install::cmd_install(cfg cfg, std::optional<fs::path> const &cli_cache_root)
    : cfg_{ std::move(cfg) }, cli_cache_root_{ cli_cache_root } {}

void cmd_install::execute() {
  auto const [m, c]{ cmd_startup_load("install",
                                      cfg_.manifest_path,
                                      cli_cache_root_,
                                      cfg_.subproject,
                                      subproject_anchor(cfg_.subproject, cfg_.project_dir),
                                      cmd_load::MUTATE) };
  install_project(cfg_, *m, *c, false);
}

namespace {

// COMMANDS name products of the whole graph, on any platform: a Windows-only tool's
// command is declared from macOS too. What would fail every run fails here: a name
// nothing provides, a command product short of a whole list element or in env, or out of
// place in a script -- or a script DEFAULT_SHELL cannot run on this host. A function's
// argv waits for the run that calls it. `complete`: `products` lacks no platform's.
void check_commands(manifest const &m,
                    std::vector<product_info> const &products,
                    bool complete) {
  auto const provided{ [&](std::string const &name) {
    return !complete || std::ranges::any_of(products, [&](product_info const &p) {
      return p.product_name == name;
    });
  } };
  auto const decl{ m.get_default_shell() };
  std::optional<resolved_shell> const shell{
    decl.is_function ? std::nullopt : std::optional{ shell_resolve_default(&decl.value) }
  };
  for (auto const &c : m.commands) {
    std::string const what{ util_path_to_utf8(m.manifest_path) + ": COMMANDS[\"" + c.name +
                            "\"]" };
    auto const is_command{ [&](std::string const &name) {  // on any platform `c` runs on
      return std::ranges::any_of(products, [&](product_info const &p) {
        return p.product_name == name && !std::holds_alternative<std::string>(p.value) &&
               util_platform_intersect(c.platforms, p.platforms) !=
                   std::vector<std::string>{ kPlatformNone };
      });
    } };
    if (std::holds_alternative<project_command::product>(c.run) && !provided(c.name)) {
      throw_runtime_error({ what, " has no run, and no package provides '", c.name, "'" });
    }
    for (auto const &text : project_command_texts(c, {})) {
      for (auto const &h : product_util_placeholders(text)) {
        if (!h.escape() && !provided(h.name)) {
          throw_runtime_error(
              { what, " runs '{{", h.name, "}}', which no package provides" });
        }
      }
    }
    for (auto const &e : project_command_argv(c, {})) {
      if (!product_util_whole_element(e)) { product_util_check_text(e, is_command, what); }
    }
    for (auto const &[name, value] : c.env) {
      product_util_check_text(value, is_command, what + ".env." + name);
    }
    if (auto const *script{ std::get_if<std::string>(&c.run) }) {
      if (shell) {
        try {
          shell_check_command_shell(*shell);
        } catch (std::exception const &e) {
          throw_runtime_error({ what, ": ", e.what() });
        }
      }
      product_expand_check_project(*script, what, shell, is_command);
    }
  }
}

}  // namespace

install_lock_scope::install_lock_scope(char const *cmd,
                                       cache &c,
                                       manifest const &m,
                                       bool required)
    : key_{ run_chain_key(m.manifest_path) },
      above_{ [] {
        auto const *const v{ env_get(env_pristine(), kEnvInstalling) };
        return v ? *v : std::string{};
      }() },
      below_{ run_chain_installing(above_, key_) },
      lock_{ c.lock_install(m.manifest_path, !below_, [&] {
        tui::info("%s: waiting for another envy installing %s",
                  cmd,
                  m.manifest_path.string().c_str());
        return false;
      }) } {
  if (lock_ ? static_cast<bool>(*lock_) : !below_) {
    installing_.emplace(run_chain_with_installing(above_, key_));
  } else if (required) {
    throw_runtime_error({ cmd,
                          ": ",
                          m.manifest_path,
                          " is installing above this call, which would wait on it" });
  }
}

bool install_project(cmd_install::cfg const &cfg,
                     manifest const &m,
                     cache &c,
                     bool for_run) {
  install_lock_scope const lock{ "install", c, m, !for_run };
  if (!lock) {
    tui::debug(
        "install: an install above this run holds %s; the run installs its "
        "closure only",
        m.manifest_path.string().c_str());
    return false;
  }
  // A run's packages bump the generation themselves when they do work (phase_completion).
  std::optional<activation_refresh_guard> refresh;
  if (!for_run) { refresh.emplace(c.root(), m.manifest_path); }

  fs::path const manifest_dir{ m.manifest_path.parent_path() };
  fs::path const bin_dir{ manifest_dir / *m.meta.bin };  // manifest::load requires it
  bool const check_runs{ cfg.queries.empty() && !m.commands.empty() };

  // Before any package runs: a bad declaration or layout fails with nothing installed.
  auto const platforms{ deploy_platforms(m.meta) };
  deploy_prepare_bin_dir(bin_dir, m.manifest_path, m.meta);

  auto const host{ engine_resolve_targets(m.packages, cfg.queries, "install") };
  // Their scripts live here too (a query names host packages only).
  auto const foreign{ cfg.queries.empty() ? engine_foreign_platforms(m)
                                          : std::vector<foreign_platform>{} };

  engine eng{ c, &m };
  eng.set_quiet_idle_outcomes(for_run);
  if (cfg.ignore_depot) { eng.set_ignore_depot(true); }

  try {
    update_luarc_types_path(manifest_dir, m.meta);
  } catch (std::exception const &e) {  // an editor's completion; packages don't need it
    tui::warn("install: cannot update .luarc.json: %s", e.what());
  }
  // Prune only from envy.lua's whole graph: '--manifest ci.lua' shares its bin dir.
  bool const whole{ cfg.queries.empty() && m.manifest_path.filename() == "envy.lua" };
  struct product_list {
    std::vector<product_info> all;
    bool complete;  // else prune nothing: a script missing here may be another host's
  };
  auto const all_products{ [&] {
    product_list products{ eng.collect_all_products(), true };
    products.complete =
        engine_visit_foreign(c, m, foreign, cfg.ignore_depot, [&](engine &other) {
          std::ranges::move(other.collect_all_products(),
                            std::back_inserter(products.all));
        });
    return products;
  } };
  auto const finalize{ [&](std::vector<product_info> products, bool prune) {
    deploy_finalize(bin_dir,
                    deploy_bin_entries(std::move(products), m),
                    platforms,
                    m.manifest_path,
                    m.meta,
                    prune);
  } };

  if (cfg.sync_only || m.packages.empty()) {
    if (!host.empty()) { eng.resolve_graph(host); }  // installs nothing
    auto const [products, complete]{ all_products() };
    if (check_runs) { check_commands(m, products, complete); }
    finalize(products, whole && complete);
    return true;
  }

  eng.set_vendor_plan(m.resolve_vendor_plan());  // collisions fail before any copy
  eng.resolve_graph(host);
  // Stamped before any phase runs: phases find their dependencies' products by bare name
  // in the bin dir. Other platforms' packages resolve after the run, so pruning waits.
  finalize(eng.collect_all_products(), whole && foreign.empty());
  eng.run_to_completion();  // throws on failure

  // Activation keeps state under the top project; the report reads this host's graph.
  if (!for_run && cfg.queries.empty() && !cfg.manifest_path && !cfg.subproject) {
    pkg_state_report_unused(eng, m);
  }

  auto const [products, complete]{ all_products() };
  if (!foreign.empty()) { finalize(products, whole && complete); }
  if (check_runs) { check_commands(m, products, complete); }
  return true;
}

}  // namespace envy
