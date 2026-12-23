#pragma once

#include "cache.h"
#include "pkg_cfg.h"
#include "pkg_key.h"
#include "pkg_phase.h"
#include "platform.h"
#include "product_value.h"
#include "sol_util.h"
#include "tree_hash.h"
#include "tui.h"
#include "util.h"

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace envy {

class engine;
enum class pkg_type;

// Bootstrap closures. Two consequences for every member, whichever closure it is in:
// it runs outside the window where resolve_weak_references() can satisfy a reference,
// so it may hold none; and its own string verbs get the platform built-in shell, since
// this work all precedes the manifest shell. Set via engine::mark_closure, which
// propagates transitively over dependencies.
enum class pkg_closure : uint8_t {
  // package-depot DEPENDS closure: never consults the depot, which breaks the
  // bootstrap circularity, and may run after the resolution loop has finished.
  depot_bootstrap = 1u << 0,
  // Some package's source.dependencies closure: runs its whole phase ladder during
  // graph resolution, because a consumer parked in spec_fetch waiting for it holds
  // the resolution barrier shut for that entire window.
  fetch = 1u << 1,
  // DEFAULT_SHELL DEPENDS closure: supplies the manifest's shell, so it cannot
  // consume it. Started lazily by the #default_shell task, whose edges hold the shell
  // until every member is installed — before any other package's first string verb.
  default_shell = 1u << 2,
};

// Every kind, for the sites that must treat them alike; a new kind is one edit here.
inline constexpr pkg_closure kAllClosures[]{ pkg_closure::depot_bootstrap,
                                             pkg_closure::fetch,
                                             pkg_closure::default_shell };

constexpr std::size_t pkg_closure_index(pkg_closure kind) {  // slot in per-closure arrays
  return static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(kind)));
}

constexpr std::string_view pkg_closure_name(pkg_closure kind) {
  switch (kind) {
    case pkg_closure::depot_bootstrap: return "package-depot dependency closure";
    case pkg_closure::fetch: return "source.dependencies closure";
    case pkg_closure::default_shell: return "DEFAULT_SHELL dependency closure";
  }
  return "dependency closure";
}

struct product_entry {
  product_value value;
  bool script = true;
  std::vector<std::string> platforms;  // empty = inherit from package

  bool is_command() const;
  // Whether its platforms and its package's both admit this host.
  bool on_host(std::vector<std::string> const &pkg_platforms) const;
};

inline bool product_entry::is_command() const {
  return !std::holds_alternative<std::string>(value);
}

inline bool product_entry::on_host(std::vector<std::string> const &pkg_platforms) const {
  return util_platform_matches(util_platform_intersect(platforms, pkg_platforms),
                               platform::os_name(),
                               platform::arch_name());
}

struct pkg {
  struct dependency_info {  // pkg and phase by which dependency must be complete
    pkg *p;
    pkg_phase needed_by;
  };

  struct product_dependency {  // product name, required phase, and resolved provider
    std::string name;
    pkg_phase needed_by{ pkg_phase::pkg_build };
    pkg *provider{ nullptr };
    std::string constraint_identity;
  };

  struct weak_reference {  // unresolved dependency, may match multiple packages or
                           // fallback
    std::string query;
    pkg_cfg const *fallback{ nullptr };
    pkg_phase needed_by{ pkg_phase::pkg_build };
    pkg *resolved{ nullptr };
    bool is_product{ false };
    std::string constraint_identity;
    std::vector<std::string> setup;
  };

  // Immutable after construction. eng is null only in unit tests, which then get
  // the platform built-in shell from pkg_default_shell().
  pkg_key const key;
  pkg_cfg const *const cfg;
  cache *const cache_ptr;
  engine *const eng;
  tui::section_handle const tui_section;

  // Execution mirror: the phase currently executing on this package's worker
  // (written by the engine's step wrapper, read by lua_ctx access gating) and
  // whether spec_fetch has completed (read on failure, to balance the pending
  // spec-fetch count exactly once).
  std::atomic<pkg_phase> current_phase{ pkg_phase::none };
  std::atomic_bool spec_fetch_completed{ false };

  // Closure memberships as a pkg_closure bitmask; a package can be in more than one.
  std::atomic<uint8_t> closures{ 0 };
  bool in_closure(pkg_closure kind) const;
  bool in_any_closure() const { return closures.load() != 0; }  // a bootstrap member

  // Outcome accounting, all read only by this package's own worker thread at
  // completion (single-writer/single-reader, no synchronization needed).
  // build_start is stamped when the worker begins spec_fetch; imported flips
  // true when the artifact came from a depot rather than a fresh build.
  std::chrono::steady_clock::time_point build_start{};
  bool imported{ false };
  bool was_cache_hit{ false };   // set by check when the payload was already cached
  bool bundle_in_situ{ false };  // BUNDLE_ONLY: local bundle used from its source dir

  // Work a cache hit can still have done, and which of the two it was -- the vendor copy
  // has an outcome worth printing where a pair draws its own row. setup_ran is atomic
  // because the pair tasks write it; completion reads both once they have joined.
  std::atomic_bool setup_ran{ false };
  bool vendor_wrote{ false };

  sol_state_guard lua;
  cache::scoped_entry_lock::ptr_t lock;

  // Single-writer fields (set during specific phases, read after)
  std::string canonical_identity_hash;
  std::string display;

  // This run's STAGE wrote straight into pkg/. With BUILD and INSTALL absent it is the
  // only writer install trusts for a pkg/ it finds populated.
  bool staged_in_place{ false };

  // This run's FETCH cloned a git source into work/stage/, so fetch/ alone cannot rebuild
  // the package and is not kept for a fetch-only export.
  bool fetch_cloned{ false };

  // The spec's VENDOR list, parsed and validated during spec_fetch so a malformed glob
  // fails before any fetch or build work. Empty selects the whole install directory.
  tree_filter vendor_filter;
  std::string vendor_outcome;

  std::filesystem::path pkg_path;
  std::optional<std::filesystem::path> spec_file_path;
  std::string result_hash;
  pkg_type type;
  int schema{ 0 };
  bool has_env{ false };  // spec declares ENV; written by spec_fetch, read once satisfied

  // SETUP pairs declared by the spec. Sorted map gives deterministic node
  // creation order. Written once during spec_fetch, read by the setup phase.
  struct setup_pair_decl {
    std::vector<std::string> platforms;  // empty = all
    std::vector<std::string> depends;    // sibling pair names (parse-validated, acyclic)
  };
  std::map<std::string, setup_pair_decl> setup_pairs;

  // Written by this package's own spec_fetch and read only after the resolution
  // barrier, so no lock: worker-local until then, immutable afterwards.
  std::vector<pkg_cfg *> owned_dependency_cfgs;

  // Dependency state — deps_mutex guards every field below. The engine's resolution
  // loop mutates these maps while worker threads traverse them. Lock one node at a
  // time; snapshot before recursing or blocking so no two pkg locks nest.
  mutable std::mutex deps_mutex;
  std::unordered_map<std::string, dependency_info> dependencies;
  std::unordered_map<std::string, product_dependency> product_dependencies;
  std::vector<weak_reference> weak_references;
  std::unordered_map<std::string, product_entry> products;
  std::vector<std::string> resolved_platforms;

  // SETUP selection: union of explicit `setup` lists from all referring cfgs
  // (manifest or dependency entries). Explicit-only — unselected pairs never
  // run. setup_selection_consumed flips when the setup phase snapshots the set;
  // a merge that adds names afterward is a hard error (selection arrived too late).
  std::unordered_set<std::string> setup_selected;
  bool setup_selection_consumed{ false };

  // Pairs above a spec's DEPENDENCIES chose (pair -> spec); a closure member holds none.
  std::map<std::string, std::string> spec_setup_selections;
  std::array<std::string, std::size(kAllClosures)> closure_reasons;  // by closure index
};

inline bool pkg::in_closure(pkg_closure kind) const {
  return (closures.load() & static_cast<uint8_t>(kind)) != 0;
}

}  // namespace envy
