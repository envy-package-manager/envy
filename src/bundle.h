#pragma once

#include "fetch.h"
#include "pkg_cfg.h"
#include "util.h"

#include "sol/forward.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

namespace envy {

class cache;

// Parsed in-memory representation of envy-bundle.lua
// Immutable after construction, shared across all specs from this bundle
struct bundle {
  std::string identity;                                // "namespace.name@revision"
  int schema{ 0 };                                     // @envy schema (0 = absent)
  std::unordered_map<std::string, std::string> specs;  // spec identity -> relative path
  std::filesystem::path cache_path;  // e.g., ~/.envy/specs/acme.toolchain@v1/

  // Look up spec path within bundle. Returns empty path if not found.
  std::filesystem::path resolve_spec_path(std::string const &spec_identity) const;

  // Parse envy-bundle.lua from cache_path and construct bundle
  // Throws on parse error or validation failure
  static bundle from_path(std::filesystem::path const &cache_path);

  // Validate bundle (threaded):
  // - All spec files exist at declared paths
  // - All spec files execute successfully in Lua
  // - All spec files have IDENTITY matching the SPECS table key
  // Throws with detailed error message on failure
  void validate(std::filesystem::path const &project_root) const;  // envy.PROJECT_ROOT

  // Parse BUNDLES table from manifest into alias -> fetch config map
  // Returns empty map if bundles_obj is nil or missing
  // Throws on invalid format
  // A declaration tagged 'ENVY_BASE' anchors on that file instead of `origin`, which
  // is how a subproject's BUNDLES keep resolving against their own directory.
  static std::unordered_map<std::string, pkg_cfg::bundle_source> parse_aliases(
      sol::object const &bundles_obj,
      pkg_decl_origin const &origin);

  // Parse inline bundle = {...} declaration directly to bundle_source
  // Throws on invalid format
  static pkg_cfg::bundle_source parse_inline(sol::table const &table,
                                             pkg_decl_origin const &origin);

  // Where `table` says to get bundle `identity`: the one reader for a BUNDLES alias, an
  // inline declaration and a pure bundle dependency.
  static pkg_cfg::bundle_source parse_source(std::string identity,
                                             sol::table const &table,
                                             pkg_decl_origin const &origin,
                                             std::string_view context);

  // Bundle → BUNDLE_ONLY package cfg, memoized by bundle identity. Every
  // referenced bundle becomes a package so it rides the ordinary scheduling,
  // progress-bar, and outcome-row machinery instead of a bundle-only copy of it;
  // spec-from-bundle cfgs name it as a source dependency, which blocks their
  // spec_fetch until the bundle is materialized.
  // `declared_by` is the spec whose DEPENDENCIES declared the bundle (null for a
  // manifest-declared one) and decides where a custom fetch function is looked up.
  // It must be the declarer, never a consumer: consumers are blocked on the bundle,
  // so their Lua state is not loaded when the bundle runs.
  static pkg_cfg *ensure_pkg_cfg(pkg_cfg::bundle_source const &src,
                                 std::filesystem::path const &decl_path,
                                 pkg_cfg const *declared_by,
                                 std::unordered_map<std::string, pkg_cfg *> &memo);

  // Configure an existing lua state's package.path to include this bundle's root.
  // Call this before loading any spec files from the bundle.
  void configure_package_path(sol::state &lua) const;
};

// Throws if a spec out of a bundle has the bundle's own identity: both would be one key,
// and the bundle, whose payload is no spec, would answer for it.
void bundle_check_spec_identity(std::string const &spec, std::string const &bundle);

// One transfer of a bundle's payload. The caller owns progress; manifest scope has none.
using bundle_fetcher =
    function_ref<void(fetch_request, std::string const &url, char const *what)>;

// A bundle's custom fetch. Needs a phase context, so it stays with whoever has one.
using bundle_custom_fetcher = function_ref<void()>;

// Put a bundle's payload in `install_dir`, whatever its source shape. Shared with the
// BUNDLE_ONLY package's spec_fetch, so the two cannot drift.
void bundle_fetch_payload(pkg_cfg::bundle_source const &src,
                          std::filesystem::path const &fetch_dir,
                          std::filesystem::path const &install_dir,
                          bundle_fetcher fetch_one,
                          bundle_custom_fetcher run_custom);

// A local bundle source, resolved against `origin`, opened at the path it keys on: its
// directories canonical, a symlinked file as named. Inside the declaring project it keys
// relative to that root however written (`envy.abspath` included), so checkouts share it;
// outside, on that absolute path, which may include the checkout's location.
pkg_cfg::local_source bundle_local_source(uri_info const &info,
                                          pkg_decl_origin const &origin);

// A local directory, read in place whatever the identity's namespace; null otherwise.
std::filesystem::path const *bundle_local_dir(pkg_cfg::bundle_source const &src);

// A bundle payload's cache entry key. `cfg` is read only for the custom-fetch shape,
// which has no fingerprint of its own; a caller without one passes null.
std::string bundle_source_key(pkg_cfg::bundle_source const &src, pkg_cfg const *cfg);

// Parse, identity-check and validate a materialized bundle, before its entry is
// finalized: `envy-complete` is never revalidated, so a bad one would be permanent.
bundle bundle_verify(std::filesystem::path const &root,
                     std::string const &expected_id,
                     std::filesystem::path const &project_root);

// A bundle's root, materialized with no engine, package or phase behind it -- manifest
// scope has none. Throws on custom fetch; a null `c` suits only a local directory.
std::filesystem::path bundle_materialize_bare(pkg_cfg::bundle_source const &src,
                                              cache *c,
                                              std::string_view fn,
                                              std::filesystem::path const &project_root);

}  // namespace envy
