#include "cmd_package.h"

#include "deploy.h"
#include "engine.h"
#include "manifest.h"
#include "pkg.h"
#include "pkg_cfg.h"
#include "pkg_key.h"
#include "reexec.h"
#include "self_deploy.h"
#include "tui.h"
#include "util.h"

#include "cli_parse.h"

#include <memory>

namespace envy {

cli_cmd &cmd_package::register_cli(cli_cmd &app, cfg &c) {
  auto &sub{ app.sub("package", "Query and install package, print package path") };
  sub.pos("identity", c.identity, "Package identity (partial matching supported)")
      .required();
  sub.opt("--manifest", c.manifest_path, "Path to envy.lua manifest");
  sub.flag("--ignore-depot", c.ignore_depot, "Ignore package depot; rebuild from source")
      .envname("ENVY_IGNORE_DEPOT");
  return sub;
}

cmd_package::cmd_package(cfg cfg,
                         std::optional<std::filesystem::path> const &cli_cache_root)
    : cfg_{ std::move(cfg) }, cli_cache_root_{ cli_cache_root } {}

void cmd_package::execute() {
  cmd_print([this](std::string &out) { run(out); });
}

void cmd_package::run(std::string &out) {
  auto const [m, c]{ cmd_startup_load("package",
                                      cfg_.manifest_path,
                                      cli_cache_root_,
                                      false,
                                      cfg_.project_dir,
                                      cmd_load::MUTATE) };

  auto const *const target{
    engine_resolve_targets(m->packages, { cfg_.identity }, "package").front()
  };

  engine eng{ *c, m.get() };
  if (cfg_.ignore_depot) { eng.set_ignore_depot(true); }
  eng.set_quiet_idle_outcomes(true);  // stderr is the caller's: `$(envy package ...)`

  eng.resolve_graph(  // install's roots, or a weak reference could pick another provider
      engine_filter_host_platform({ m->packages.begin(), m->packages.end() }));
  deploy_refresh(eng);

  pkg *p{ eng.find_exact(pkg_key{ *target }) };
  if (!p) { throw_runtime_error({ "package: spec not found in graph" }); }

  eng.wait_for_completion({ p->key });

  if (p->type != pkg_type::CACHE_MANAGED) {
    throw_runtime_error({ "package: package is not cache-managed" });
  }

  out = p->pkg_path.string() + "\n";
}

}  // namespace envy
