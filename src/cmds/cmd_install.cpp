#include "cmd_install.h"

#include "activation.h"
#include "deploy.h"
#include "engine.h"
#include "luarc.h"
#include "manifest.h"
#include "pkg_state.h"
#include "util.h"

#include "cli_parse.h"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace envy {

namespace fs = std::filesystem;

cli_cmd &cmd_install::register_cli(cli_cmd &app, cfg &c) {
  auto &sub{ app.sub("install", "Install packages and deploy product scripts") };
  sub.pos("queries", c.queries, "Package queries to install (install all if omitted)");
  auto const manifest_opt{
    sub.opt("--manifest", c.manifest_path, "Path to envy.lua manifest")
  };
  sub.flag("--subproject", c.subproject, "Use nearest manifest instead of walking to root")
      .excludes(manifest_opt);
  sub.flag("--sync-only", c.sync_only, "Deploy product scripts; install nothing");
  sub.flag("--strict", c.strict, "Error on non-envy-managed product script conflicts");
  sub.opt("--platform",
          c.platform_flag,
          "Script platform: posix, windows, or all (default: current OS)")
      .one_of("posix,windows,all");
  sub.flag("--ignore-depot", c.ignore_depot, "Ignore package depot; rebuild from source")
      .envname("ENVY_IGNORE_DEPOT");
  return sub;
}

cmd_install::cmd_install(cfg cfg, std::optional<fs::path> const &cli_cache_root)
    : cfg_{ std::move(cfg) }, cli_cache_root_{ cli_cache_root } {}

void cmd_install::execute() {
  auto const [m,
              c]{ cmd_startup_load("install",
                                   cfg_.manifest_path,
                                   cli_cache_root_,
                                   cfg_.subproject,
                                   subproject_anchor(cfg_.subproject, cfg_.project_dir)) };
  activation_refresh_guard const refresh{ c->root(), m->manifest_path };

  fs::path const manifest_dir{ m->manifest_path.parent_path() };
  auto const bin_dir{ [&]() -> std::optional<fs::path> {  // --sync-only, or '@envy deploy'
    if (!m->meta.bin) {
      if (cfg_.sync_only) {
        throw_runtime_error({ "install: --sync-only needs an '@envy bin' directive" });
      }
      return std::nullopt;
    }
    if (!cfg_.sync_only && !m->meta.deploy.value_or(false)) { return std::nullopt; }
    return manifest_dir / *m->meta.bin;
  }() };

  if (bin_dir) {
    update_luarc_types_path(manifest_dir, m->meta);
    std::error_code ec;
    fs::create_directories(*bin_dir, ec);
    if (ec) {
      throw_runtime_error(
          { "install: failed to create bin directory ", *bin_dir, ": ", ec.message() });
    }
  }

  auto const targets{ engine_resolve_targets(m->packages, cfg_.queries, "install") };
  if (targets.empty()) { return; }

  engine eng{ *c, m.get() };
  if (cfg_.ignore_depot) { eng.set_ignore_depot(true); }
  // Before the run, so a collision fails with nothing copied.
  eng.set_vendor_plan(m->resolve_vendor_plan());

  bool const whole{ cfg_.queries.empty() };  // only the whole graph knows what is stale
  auto const stamp{ [&](bool prune) {
    deploy_finalize(*bin_dir,
                    eng.collect_all_products(),
                    util_parse_platform_flag(cfg_.platform_flag),
                    cfg_.strict,
                    m->manifest_path,
                    m->meta,
                    prune);
  } };

  if (cfg_.sync_only) {  // no payload phase runs, so other platforms' packages resolve too
    eng.resolve_graph(targets);
    stamp(whole);
    return;
  }

  auto const host{ engine_filter_host_platform(targets) };
  std::vector<pkg_cfg const *> other_platforms;
  std::ranges::copy_if(targets, std::back_inserter(other_platforms), [&](auto const *t) {
    return std::ranges::find(host, t) == host.end();
  });

  // Stamped before any phase runs: a phase finds its dependencies' products by bare name
  // in the bin dir. Other platforms' packages resolve after the run, so pruning waits.
  eng.resolve_graph(host);
  if (bin_dir) { stamp(whole && other_platforms.empty()); }
  eng.run_to_completion();

  // Activation keeps state under the top project; the report reads this host's graph.
  if (whole && !cfg_.manifest_path && !cfg_.subproject) {
    pkg_state_report_unused(eng, *m);
  }

  if (bin_dir && whole && !other_platforms.empty()) {
    eng.resolve_graph(other_platforms);
    stamp(true);
  }
}

}  // namespace envy
