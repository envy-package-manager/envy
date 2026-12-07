#include "cmd_install.h"

#include "activation.h"
#include "deploy.h"
#include "engine.h"
#include "luarc.h"
#include "manifest.h"
#include "pkg_state.h"
#include "tui.h"
#include "util.h"

#include "cli_parse.h"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <memory>
#include <optional>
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
  sub.flag("--strict", c.strict, "Error on non-envy-managed product script conflicts");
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
  activation_refresh_guard const refresh{ c->root(), m->manifest_path };

  fs::path const manifest_dir{ m->manifest_path.parent_path() };
  fs::path const bin_dir{ manifest_dir / *m->meta.bin };  // manifest::load requires it
  bool const deploy{ m->meta.deploy.value_or(false) };
  bool const stamp{ cfg_.sync_only || deploy };

  // Before any package runs: a bad declaration or layout fails with nothing installed.
  auto const platforms{ stamp ? deploy_platforms(m->meta) : std::vector<platform_id>{} };
  if (stamp) { deploy_prepare_bin_dir(bin_dir, m->manifest_path, m->meta); }
  if (cfg_.sync_only && !deploy) {
    tui::warn("deployment is disabled in %s", m->manifest_path.string().c_str());
    tui::info("Add '-- @envy deploy \"true\"' to enable product script deployment");
  }

  auto const targets{ engine_resolve_targets(m->packages, cfg_.queries, "install") };
  if (targets.empty() && !stamp) { return; }  // an empty manifest's bin dir still stamps

  engine eng{ *c, m.get() };
  if (cfg_.ignore_depot) { eng.set_ignore_depot(true); }

  if (stamp) { update_luarc_types_path(manifest_dir, m->meta); }
  // Prune only from envy.lua's whole graph: '--manifest ci.lua' shares its bin dir.
  bool const whole{ cfg_.queries.empty() && m->manifest_path.filename() == "envy.lua" };
  auto const finalize{ [&](bool prune) {
    deploy_finalize(bin_dir,
                    eng.collect_all_products(),
                    platforms,
                    cfg_.strict,
                    m->manifest_path,
                    m->meta,
                    prune);
  } };

  if (cfg_.sync_only || targets.empty()) {
    // Products feed only product scripts: deployment off, launchers need no resolve.
    if (deploy && !targets.empty()) { eng.resolve_graph(targets); }  // installs nothing
    finalize(whole);
    return;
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

  eng.set_vendor_plan(m->resolve_vendor_plan());  // collisions fail before any copy
  eng.resolve_graph(host);
  // Stamped before any phase runs: phases find their dependencies' products by bare name
  // in the bin dir. Other platforms' packages resolve after the run, so pruning waits.
  if (stamp) { finalize(whole && other.empty()); }
  eng.run_to_completion();  // throws on failure

  // Activation keeps state under the top project; the report reads this host's graph.
  if (cfg_.queries.empty() && !cfg_.manifest_path && !cfg_.subproject) {
    pkg_state_report_unused(eng, *m);
  }

  if (stamp && !other.empty()) {
    eng.resolve_graph(other);
    finalize(whole);
  }
}

}  // namespace envy
