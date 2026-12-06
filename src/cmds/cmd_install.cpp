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
  // A query would stamp part of the bin dir, and only the whole graph knows what is stale.
  sub.flag("--sync-only", c.sync_only, "Stamp the bin dir; install nothing")
      .excludes(queries);
  sub.flag("--strict", c.strict, "Error on non-envy-managed product script conflicts");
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

  // The bin dir this run stamps: always under --sync-only, else only with '@envy deploy'.
  fs::path const manifest_dir{ m->manifest_path.parent_path() };
  auto const bin_dir{ [&]() -> std::optional<fs::path> {
    if (!m->meta.bin) {
      if (cfg_.sync_only) {
        throw_runtime_error({ "install: --sync-only needs an '@envy bin' directive" });
      }
      return std::nullopt;
    }
    if (!cfg_.sync_only && !m->meta.deploy.value_or(false)) { return std::nullopt; }
    return manifest_dir / *m->meta.bin;
  }() };

  // Before any package runs, so a manifest missing it fails having changed nothing.
  auto const platforms{ bin_dir ? deploy_platforms(m->meta, "install")
                                : std::vector<platform_id>{} };

  auto const targets{ engine_resolve_targets(m->packages, cfg_.queries, "install") };
  // An empty manifest still owns its bin dir: launchers, .luarc.json, stale scripts.
  if (targets.empty() && !bin_dir) { return; }

  engine eng{ *c, m.get() };
  if (cfg_.ignore_depot) { eng.set_ignore_depot(true); }

  bool const whole{ cfg_.queries.empty() };  // only the whole graph knows what is stale
  if (cfg_.sync_only) {
    eng.resolve_graph(targets);  // no payload phase runs, so every platform's resolves
  } else if (!targets.empty()) {
    eng.set_vendor_plan(m->resolve_vendor_plan());  // before the run: fail, copy nothing
    eng.run_full(targets);  // host packages only; throws on any failure

    // Activation keeps state under the top project; the report reads this host's graph.
    if (whole && !cfg_.manifest_path && !cfg_.subproject) {
      pkg_state_report_unused(eng, *m);
    }

    // Other platforms' packages still own scripts here: resolve them, or a whole run
    // would prune a linux-only tool's script on macOS.
    if (bin_dir && whole) {
      auto const host{ engine_filter_host_platform(targets) };
      std::vector<pkg_cfg const *> other;
      std::ranges::copy_if(targets, std::back_inserter(other), [&](auto const *t) {
        return std::ranges::find(host, t) == host.end();
      });
      if (!other.empty()) { eng.resolve_graph(other); }
    }
  }

  if (!bin_dir) { return; }

  update_luarc_types_path(manifest_dir, m->meta);
  std::error_code ec;
  fs::create_directories(*bin_dir, ec);
  if (ec) {
    throw_runtime_error(
        { "install: failed to create bin directory ", *bin_dir, ": ", ec.message() });
  }
  deploy_finalize(*bin_dir,
                  eng.collect_all_products(),
                  platforms,
                  cfg_.strict,
                  m->manifest_path,
                  m->meta,
                  whole);
}

}  // namespace envy
