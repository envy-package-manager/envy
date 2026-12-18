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
// argv waits for the run that calls it.
void check_commands(manifest const &m, std::vector<product_info> const &products) {
  auto const provided{ [&](std::string const &name) {
    return std::ranges::any_of(products, [&](product_info const &p) {
      return p.product_name == name;
    });
  } };
  auto const is_command{ [&](std::string const &name) {
    return std::ranges::any_of(products, [&](product_info const &p) {
      return p.product_name == name && !std::holds_alternative<std::string>(p.value);
    });
  } };
  auto const decl{ m.get_default_shell() };
  std::optional<resolved_shell> const shell{
    decl.is_function ? std::nullopt : std::optional{ shell_resolve_default(&decl.value) }
  };
  for (auto const &c : m.commands) {
    std::string const what{ util_path_to_utf8(m.manifest_path) + ": COMMANDS[\"" + c.name +
                            "\"]" };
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
      if (auto const *choice{ shell ? std::get_if<shell_choice>(&*shell) : nullptr }) {
        try {
          shell_check_command_shell(*choice);
        } catch (std::exception const &e) {
          throw_runtime_error({ what, ": ", e.what() });
        }
      }
      product_expand_check_project(*script, what, shell, is_command);
    }
  }
}

}  // namespace

bool install_project(cmd_install::cfg const &cfg,
                     manifest const &m,
                     cache &c,
                     bool for_run) {
  // An install of this manifest above this call -- a SETUP pair's command is its child --
  // holds the lock for good: never wait on it. Any other holder finishes first.
  std::string const key{ run_chain_key(m.manifest_path) };
  std::string const *const above{ env_get(env_pristine(), kEnvInstalling) };
  std::string_view const chain{ above ? std::string_view{ *above } : std::string_view{} };
  auto const lock{ c.lock_install(m.manifest_path, !run_chain_installing(chain, key), [&] {
    tui::info("install: waiting for another envy installing %s",
              m.manifest_path.string().c_str());
  }) };
  if (!lock) {
    if (!for_run) {
      throw_runtime_error({ "install: ",
                            m.manifest_path,
                            " is installing above this call, which would wait on it" });
    }
    tui::debug(
        "install: an install above this run holds %s; the run installs its "
        "closure only",
        m.manifest_path.string().c_str());
    return false;
  }
  env_installing_scope const installing{ run_chain_with_installing(chain, key) };
  // A run's packages bump the generation themselves when they do work (phase_completion).
  std::optional<activation_refresh_guard> refresh;
  if (!for_run) { refresh.emplace(c.root(), m.manifest_path); }

  fs::path const manifest_dir{ m.manifest_path.parent_path() };
  fs::path const bin_dir{ manifest_dir / *m.meta.bin };  // manifest::load requires it
  bool const deploy{ m.meta.deploy.value_or(false) };
  bool const stamp{ cfg.sync_only || deploy };
  bool const check_runs{ cfg.queries.empty() && !m.commands.empty() };

  // Before any package runs: a bad declaration or layout fails with nothing installed.
  auto const platforms{ stamp ? deploy_platforms(m.meta) : std::vector<platform_id>{} };
  if (stamp) { deploy_prepare_bin_dir(bin_dir, m.manifest_path, m.meta); }
  if (cfg.sync_only && !deploy) {
    tui::warn("deployment is disabled in %s", m.manifest_path.string().c_str());
    tui::info("Add '-- @envy deploy \"true\"' to enable product script deployment");
  }

  auto const targets{ engine_resolve_targets(m.packages, cfg.queries, "install") };
  if (targets.empty() && !stamp) {  // an empty manifest's bin dir still stamps
    if (check_runs) { check_commands(m, {}); }
    return true;
  }

  engine eng{ c, &m };
  eng.set_quiet_idle_outcomes(for_run);
  if (cfg.ignore_depot) { eng.set_ignore_depot(true); }

  if (stamp) { update_luarc_types_path(manifest_dir, m.meta); }
  // Prune only from envy.lua's whole graph: '--manifest ci.lua' shares its bin dir.
  bool const whole{ cfg.queries.empty() && m.manifest_path.filename() == "envy.lua" };
  auto const finalize{ [&](bool prune) {
    deploy_finalize(bin_dir,
                    deploy_bin_entries(eng.collect_all_products(), m),
                    platforms,
                    m.manifest_path,
                    m.meta,
                    prune);
  } };

  if (cfg.sync_only || targets.empty()) {
    // Products feed only product scripts: deployment off, launchers need no resolve.
    if ((deploy || check_runs) && !targets.empty()) {
      eng.resolve_graph(targets);  // installs nothing
    }
    if (check_runs) { check_commands(m, eng.collect_all_products()); }
    finalize(whole);
    return true;
  }

  auto const host{ engine_filter_host_platform(targets) };
  auto const other{
    [&] {  // their scripts live here too (a query names host packages only)
      std::vector<pkg_cfg const *> v;
      std::ranges::copy_if(targets, std::back_inserter(v), [&](auto const *t) {
        return std::ranges::find(host, t) == host.end();
      });
      return v;
    }()
  };

  eng.set_vendor_plan(m.resolve_vendor_plan());  // collisions fail before any copy
  eng.resolve_graph(host);
  // Stamped before any phase runs: phases find their dependencies' products by bare name
  // in the bin dir. Other platforms' packages resolve after the run, so pruning waits.
  if (stamp) { finalize(whole && other.empty()); }
  eng.run_to_completion();  // throws on failure

  // Activation keeps state under the top project; the report reads this host's graph.
  if (!for_run && cfg.queries.empty() && !cfg.manifest_path && !cfg.subproject) {
    pkg_state_report_unused(eng, m);
  }

  if ((stamp || check_runs) && !other.empty()) { eng.resolve_graph(other); }
  if (stamp && !other.empty()) { finalize(whole); }
  if (check_runs) { check_commands(m, eng.collect_all_products()); }
  return true;
}

}  // namespace envy
