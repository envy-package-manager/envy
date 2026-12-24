#include "cmd_cache.h"

#include "activation.h"
#include "cache.h"
#include "manifest.h"
#include "platform.h"
#include "reexec.h"
#include "self_deploy.h"
#include "tui.h"
#include "util.h"

#include "cli_parse.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace envy {

namespace {

// Child directories of `dir`, name-sorted, symlinks dropped: a linked tree is
// billed to whoever owns it, and following one would double-count.
std::vector<platform::dir_entry> child_dirs(std::filesystem::path const &dir) {
  auto entries{ platform::dir_list(dir) };
  std::erase_if(entries,
                [](platform::dir_entry const &e) { return !e.is_dir || e.is_symlink; });
  util_sort(entries, [](platform::dir_entry const &a, platform::dir_entry const &b) {
    return a.name < b.name;
  });
  return entries;
}

}  // namespace

cli_cmd &cmd_cache::register_cli(cli_cmd &app, cfg &c) {
  auto &sub{ app.sub("cache", "Show cache location and disk usage") };

  auto const root_flag{
    sub.flag("--root", c.want_root, "Print the resolved cache root and nothing else")
  };
  auto const user_wide_flag{ sub.flag("--user-wide-root",
                                      c.want_user_wide,
                                      "Print the user-wide cache root and nothing else") };
  auto const local_flag{
    sub.flag("--local", c.want_local, "Use this project's own cache tree from now on")
  };
  auto const shared_flag{
    sub.flag("--shared", c.want_shared, "Use the user-wide cache from now on")
  };
  auto const self_deploy_flag{ sub.flag(
      "--self-deploy",
      c.want_self_deploy,
      "Fail unless this envy is installed in the resolved cache root") };

  // One action per invocation: combining them would have to pick an order, and there is
  // no sensible one.
  root_flag.excludes(local_flag).excludes(shared_flag).excludes(user_wide_flag);
  user_wide_flag.excludes(local_flag).excludes(shared_flag);
  local_flag.excludes(shared_flag);
  self_deploy_flag.excludes(root_flag)
      .excludes(user_wide_flag)
      .excludes(local_flag)
      .excludes(shared_flag);

  sub.finalize(
      [](void *p) -> char const * {
        auto &sel{ *static_cast<cfg *>(p) };
        if (sel.want_root) { sel.act = cfg::action::PRINT_ROOT; }
        if (sel.want_user_wide) { sel.act = cfg::action::PRINT_USER_WIDE_ROOT; }
        if (sel.want_local) { sel.act = cfg::action::SET_LOCAL; }
        if (sel.want_shared) { sel.act = cfg::action::SET_SHARED; }
        if (sel.want_self_deploy) { sel.act = cfg::action::SELF_DEPLOY; }
        return nullptr;
      },
      &c);
  return sub;
}

cmd_cache::cmd_cache(cmd_cache::cfg cfg,
                     std::optional<std::filesystem::path> const &cli_cache_root)
    : cfg_{ std::move(cfg) }, cli_cache_root_{ cli_cache_root } {}

void cmd_cache::set_mode(envy_meta const &meta,
                         std::filesystem::path const &manifest_dir,
                         cache_mode requested) {
  if (manifest_dir.empty()) {
    throw_runtime_error(
        { "cache: no envy.lua found, so there is no project to record a cache mode for" });
  }
  meta.require_host("cache");
  auto const ovr{ cli_cache_root_ ? std::optional{ resolve_cache_root(
                                        { .cli_override = cli_cache_root_ }) }
                                  : std::nullopt };  // a bad one fails before the write
  // So does this, even under an explicit root: it decides whether a marker is redundant,
  // and ignoring it would drop the user's choice once that root is gone.
  auto const mode_override{ parse_cache_mode_override(
      meta.cache_request(std::nullopt, manifest_dir).mode_override) };

  auto const state{ resolve_state_dir(meta.state_dir, manifest_dir) };

  // Only to report what the root *was*, so a failure to determine it must not stop the
  // write. Both markers present is exactly that case: it throws, and this command -- the
  // one that owns the markers -- is the one best placed to normalize it, so it must not be
  // the one blocked by it. `--root` and the report still surface the error.
  auto const before{ [&]() -> std::optional<std::filesystem::path> {
    try {
      return resolve_cache_root(meta.cache_request(std::nullopt, manifest_dir)).root;
    } catch (std::exception const &) { return std::nullopt; }
  }() };

  // What the project itself asks for, markers ignored. Matching it means the user is
  // clearing a marker rather than setting one, unless ENVY_CACHE_MODE_OVERRIDE disagrees.
  auto const declared{ resolve_cache_mode(false,
                                          false,
                                          std::nullopt,
                                          meta.declared_cache_mode,
                                          meta.cache_local.has_value()) };

  std::filesystem::create_directories(*state);
  auto const [wanted, other]{
    requested == cache_mode::LOCAL
        ? std::pair{ *state / kCacheLocalMarker, *state / kCacheSharedMarker }
        : std::pair{ *state / kCacheSharedMarker, *state / kCacheLocalMarker }
  };

  // One rename or one write: a kill leaves the old choice or the new one, never both
  // markers. remove() throws for a real failure, not for a file that is not there.
  if (requested == declared && requested == mode_override.value_or(requested)) {
    std::filesystem::remove(other);
    std::filesystem::remove(wanted);
  } else if (std::filesystem::exists(other)) {
    std::filesystem::rename(other, wanted);
  } else {
    util_write_file(wanted, "");
  }

  auto const after{ resolve_cache_root(meta.cache_request(std::nullopt, manifest_dir)) };
  auto const &next{ ovr ? *ovr : after };
  self_deploy::ensure(next.root, next.mode);  // the tree the next command resolves
  tui::print_stdout("Cache: %s  (%s)\n",
                    after.root.string().c_str(),
                    cache_root_tier_name(after.tier));

  if (before && *before != after.root) {
    if (std::filesystem::exists(*before)) {  // open shells watch, and name, the old tree
      activation_gen_bump(activation_genfile(
          *before,
          util_canonical_path(manifest_dir / "envy.lua").parent_path()));
    }

    // Named, not moved: relocating a multi-GB tree across filesystems is slow and races
    // any other envy process holding a cache lock. Deleting it is the user's call.
    tui::print_stdout("Previous: %s (no longer used; remove it when convenient)\n",
                      before->string().c_str());
  }
}

void cmd_cache::execute() {
  // The report is about the project's cache, so the manifest's cache directives count here
  // exactly as they do for every other command -- read from the manifest's text, never by
  // running its Lua: a disk-usage report must not execute a project.
  //
  // --local/--shared write into the project, so they discover it whatever else is set.
  // The reporting actions skip discovery under an override, because the override already
  // decides the answer and both discovery and directive parsing throw: reading a manifest
  // that cannot change the result would turn any broken envy.lua in an ancestor directory
  // into a failed report.
  bool const writes_marker{ cfg_.act == cfg::action::SET_LOCAL ||
                            cfg_.act == cfg::action::SET_SHARED };

  // Manifest-blind by construction, and answered before discovery so the parity oracle
  // still works inside a project whose envy.lua does not parse.
  if (cfg_.act == cfg::action::PRINT_USER_WIDE_ROOT) {
    auto const user_wide{ resolve_user_wide_cache_root(cli_cache_root_) };
    if (!user_wide) {
      throw_runtime_error({ "cache: cannot determine a user-wide cache root: ",
                            platform::get_default_cache_root_env_vars(),
                            " unset or relative" });
    }
    tui::print_stdout("%s\n", user_wide->string().c_str());
    return;
  }

  envy_meta meta;
  std::filesystem::path manifest_dir;
  if (writes_marker || !cli_cache_root_) {
    // The bin dir that invoked us decides the project, not the cwd -- so
    // `B/bin/envy cache --local` records B's choice even when standing in A.
    auto const start{ manifest::discovery_start_dir(cfg_.project_dir) };
    if (auto const found{ manifest::discover(false, start) }) {
      if (cfg_.act != cfg::action::SELF_DEPLOY) {  // plumbing; the next command judges
        found->meta.report_unknown(reexec_self_version());  // `cache` never re-execs
      }
      meta = found->meta;
      manifest_dir = found->path.parent_path();
      manifest::trace_resolved(found->path,
                               start,
                               cfg_.project_dir ? "project" : "cwd",
                               false);
    }
  }

  if (writes_marker) {
    set_mode(meta,
             manifest_dir,
             cfg_.act == cfg::action::SET_LOCAL ? cache_mode::LOCAL : cache_mode::SHARED);
    return;
  }

  auto const resolved{ resolve_cache_root(
      meta.cache_request(cli_cache_root_, manifest_dir)) };
  auto const &root{ resolved.root };

  if (cfg_.act == cfg::action::SELF_DEPLOY) {
    if (!self_deploy::install(root)) {
      throw_runtime_error(
          { "cache: envy " ENVY_VERSION_STR " is not installed in ", root });
    }
    tui::print_stdout("%s\n", root.string().c_str());  // where a launcher may look
    return;
  }

  self_deploy::ensure(root, resolved.mode);
  if (cfg_.act == cfg::action::PRINT_ROOT) {
    tui::print_stdout("%s\n", root.string().c_str());
    return;
  }

  std::vector<cmd_size_row> packages, deployments, other;
  auto const packages_dir{ root / "packages" };
  for (auto const &identity : child_dirs(packages_dir)) {
    auto const identity_dir{ packages_dir / identity.name };
    for (auto const &variant : child_dirs(identity_dir)) {
      packages.push_back(
          { identity.name + "/" + variant.name, identity_dir / variant.name });
    }
  }

  auto const envy_dir{ root / "envy" };
  for (auto const &version : child_dirs(envy_dir)) {
    deployments.push_back({ version.name, envy_dir / version.name });
  }

  // Everything else the cache holds (specs, locks, ...) so the total reconciles.
  for (auto const &e : child_dirs(root)) {
    if (e.name != "packages" && e.name != "envy") {
      other.push_back({ e.name, root / e.name });
    }
  }

  tui::print_stdout("Cache: %s  (%s)\n",
                    root.string().c_str(),
                    cache_root_tier_name(resolved.tier));
  cmd_print_sizes("[cache]",
                  { { "Packages:", std::move(packages) },
                    { "Envy deployments:", std::move(deployments) },
                    { "Other:", std::move(other) } });
}

}  // namespace envy
