#pragma once

#include "glob.h"
#include "pkg_phase.h"
#include "uri.h"
#include "util.h"

#include "sol/forward.hpp"

#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace envy {

class pkg_cfg_pool;

// What declared an entry, and what its relative paths resolve against: the two differ
// only for a subproject's manifest, whose paths were written relative to itself.
struct pkg_decl_origin {
  std::filesystem::path declaring_file;  // provenance, project root, custom-fetch key
  std::filesystem::path anchor;          // relative-path base; its parent dir is used
  std::filesystem::path project{};       // the declaring project's root; see project_root

  // Implicit on purpose: every declaration but a subproject's anchors on its declarer.
  pkg_decl_origin(std::filesystem::path p) : declaring_file{ p }, anchor{ std::move(p) } {}
  pkg_decl_origin(std::filesystem::path declarer,
                  std::filesystem::path base,
                  std::filesystem::path project_root = {})
      : declaring_file{ std::move(declarer) },
        anchor{ std::move(base) },
        project{ std::move(project_root) } {}

  // A manifest is its project's root, so an unset `project` means the anchor's directory;
  // a spec sets it to the root its declaration chain began in.
  std::filesystem::path project_root() const;
};

inline std::filesystem::path pkg_decl_origin::project_root() const {
  return project.empty() ? anchor.parent_path() : project;
}

// Reserved keys a subproject's entries carry: the file their relative paths
// anchor on, and the BUNDLES table their aliases resolve against.
inline constexpr char kEnvyBaseKey[]{ "ENVY_BASE" };
inline constexpr char kEnvyBundlesKey[]{ "ENVY_BUNDLES" };

// "namespace.name@revision", with all three parts non-empty and path-safe.
// "namespace.name" alone names a state dir, so it can't end in '.': Win32 strips it,
// aliasing another spec.
bool pkg_cfg_identity_is_valid(std::string const &identity);

// One id per parsed custom-fetch declaration, so copies of a declaration stay
// recognizable as one. Monotonic, never reused, and never hashed into a cache key.
std::uint64_t next_custom_fetch_decl_id();

// Where an entry table was written. It decides the keys the table may carry, whether a
// source-less entry is legal, and whether a `source = { fetch = ... }` could ever run.
enum class pkg_entry_shape {
  MANIFEST_PACKAGE,  // a manifest PACKAGES entry
  DEPENDENCY,        // a spec's DEPENDENCIES entry
  FETCH_DEPENDENCY,  // a source.dependencies entry (spec or BUNDLES declaration)
  WEAK_FALLBACK,     // the table under an entry's `weak = {...}`
  COUNT,             // sentinel; keep last
};

// rules_for's switch ends in a fallback return, so a new shape would silently inherit
// DEPENDENCY rules; its static_assert on this count fails to compile instead.
constexpr int kPkgEntryShapeCount{ static_cast<int>(pkg_entry_shape::COUNT) };

struct pkg_cfg : unmovable {
 private:
  struct ctor_tag {
    ctor_tag() = default;
    friend class pkg_cfg_pool;
  };

 public:
  ~pkg_cfg() = default;

  struct remote_source {
    std::string url;
    std::string sha256;
    std::optional<std::string> subdir;  // Path within archive to spec entry point
  };

  struct local_source {
    std::filesystem::path file_path;   // Can be file or directory
    std::filesystem::path declared{};  // key form: project-relative, or canonical absolute
    std::string sha256{};  // of a project's own archive: another's has the same `declared`
  };

  struct git_source {
    std::string url;
    std::string ref;  // full commit sha, or an advertised branch/tag name
    std::optional<std::string> subdir;
    std::optional<glob_filter> submodules;  // none when unset, all when empty
  };

  struct fetch_function {     // Spec defines custom fetch()
    std::string fingerprint;  // sol_util_fingerprint's
  };

  struct weak_ref {};  // Reference-only or weak dependency (no source)

  // Custom fetch source for bundles: fetch function + dependencies
  struct custom_fetch_source {
    std::vector<pkg_cfg *> dependencies;  // Needed before fetch function can run
    // Which parsed declaration this is. Copies of one `source = { fetch = ... }` share
    // it — one alias reached twice is one declaration — two parses never do.
    std::uint64_t decl_id{ next_custom_fetch_decl_id() };
    std::string fingerprint;  // the function's, by sol_util_fingerprint
  };

  // Bundle source: spec comes from within a bundle
  struct bundle_source {
    std::string bundle_identity;  // The bundle's identity
    // The underlying fetch source for the bundle itself
    std::variant<remote_source, local_source, git_source, custom_fetch_source>
        fetch_source;
  };

  using source_t = std::variant<remote_source,
                                local_source,
                                git_source,
                                fetch_function,
                                weak_ref,
                                bundle_source>;

  pkg_cfg(ctor_tag,
          std::string identity,
          source_t source,
          std::string serialized_options,
          std::optional<pkg_phase> needed_by,
          pkg_cfg const *parent,
          pkg_cfg *weak,
          std::vector<pkg_cfg *> source_dependencies,
          std::optional<std::string> product,
          std::filesystem::path declaring_file_path);

  std::string identity;  // "namespace.name@version"
  source_t source;
  std::string serialized_options;      // Serialized Lua table literal (empty "{}" if none)
  std::optional<pkg_phase> needed_by;  // Phase dependency annotation
  mutable pkg_cfg const *parent{ nullptr };  // Owning parent cfg
  pkg_cfg *weak{ nullptr };                  // Weak fallback cfg (if any)

  // Custom source fetch (nested source dependencies)
  std::vector<pkg_cfg *> source_dependencies{};  // Needed for fetching this spec

  // Product name if this is a product-based dependency
  std::optional<std::string> product;

  // Provenance: manifest or parent spec file that declared this cfg
  std::filesystem::path declaring_file_path;

  // Platform constraints (empty = all platforms)
  std::vector<std::string> platforms;

  // SETUP pair selection (manifest or dependency entries; never hashed into the
  // package key). Explicit-only: nullopt or empty list selects nothing; the
  // effective set is the union across all referrers, closed over pair DEPENDS.
  std::optional<std::vector<std::string>> setup;

  // Manifest PACKAGES only; a dependency entry cannot carry it. nullopt is not
  // vendored, empty means derive a name under VENDOR_ROOT, else that exact directory.
  std::optional<std::string> vendor;

  // `vendor = { auto_sync = false }` exempts a package from the wipe-and-recopy: a
  // vendored copy that no longer matches is reported and left alone. nullopt is the
  // default, which repairs.
  std::optional<bool> vendor_auto_sync;

  // Which bundle contains this spec. A spec from one (not the bundle itself) holds that
  // bundle's package cfg as its sole source dependency.
  std::optional<std::string> bundle_identity;

  // Resolves a `weak = {...}` naming a `bundle`, which only the declaring spec can: the
  // one weak-fallback rule `shape` doesn't decide. Empty leaves `bundle` an unknown key.
  using weak_bundle_parser = function_ref<pkg_cfg *(sol::table const &)>;

  // Parse pkg_cfg from Sol2 object (allocates via pool). `shape` names where the entry
  // was written; every rule that differs between entry positions hangs off it.
  static pkg_cfg *parse(sol::object const &lua_val,
                        pkg_decl_origin const &origin,
                        pkg_entry_shape shape,
                        weak_bundle_parser weak_bundle = {});

  // Parse pkg_cfg directly from Lua stack (for tables containing functions)
  // Used primarily for testing; production code should use parse() with sol::object
  static pkg_cfg *parse_from_stack(sol::state_view lua,
                                   int index,
                                   pkg_decl_origin const &origin,
                                   pkg_entry_shape shape);

  // Parse one `source.dependencies` entry, for either a spec's source table or a
  // BUNDLES declaration's. Same as the FETCH_DEPENDENCY shape except that the entry
  // must name a 'spec' and be a strong reference — reference-only and `weak = {...}`
  // forms are both rejected. The weak pass runs only at a resolution barrier, after every
  // spec_fetch has finished, so no dependency edge could ever gate the fetch
  // function waiting on the entry.
  static pkg_cfg *parse_fetch_dependency(sol::object const &entry,
                                         pkg_decl_origin const &origin);

  // Every entry of a `source = { fetch, dependencies }` table's `dependencies`, a spec's
  // or a bundle's; empty when it has none.
  static std::vector<pkg_cfg *> parse_fetch_dependencies(sol::table const &source_table,
                                                         pkg_decl_origin const &origin);

  // Serialize sol::object to canonical string for stable package option hashing
  static std::string serialize_option_table(sol::object const &val);

  // Format canonical key: "identity" or "identity{opt=val,...}"
  // Used for logging, result maps, and any place needing a unique package identifier
  static std::string format_key(std::string const &identity,
                                std::string const &serialized_options);

  std::string format_key() const;
  bool is_remote() const;
  bool is_local() const;
  bool is_git() const;
  bool has_fetch_function() const;
  bool is_weak_reference() const;
  bool is_bundle_source() const;
  bool is_from_bundle() const;  // True if this spec comes from within a bundle
  bool is_bundle() const;       // The bundle package itself: identity == bundle_identity

  // The one arena every cfg is allocated from; it lives for the process, so the raw
  // pointers parsing hands out never dangle. See docs/pkg_cfg_ownership.md.
  static pkg_cfg_pool *pool();

  // The no-manifest fallback for SETUP pair cwd (phase_setup's pair_project_root): walk
  // the parent chain to the root cfg and take its declaring file's directory, else the
  // current directory. A resolved manifest names the project root itself.
  static std::filesystem::path compute_project_root(pkg_cfg const *cfg);

  // The directory of the manifest this cfg's declaration chain began in -- a subproject's
  // own -- canonical; empty when the root cfg names no file. Never the CWD.
  static std::filesystem::path declaring_project_root(pkg_cfg const &cfg);

 private:
  friend class pkg_cfg_pool;
};

class pkg_cfg_pool {
 public:
  template <class... Args>
  pkg_cfg *emplace(Args &&...args) {
    std::lock_guard const lock(mutex_);
    storage_.emplace_back(pkg_cfg::ctor_tag{}, std::forward<Args>(args)...);
    return &storage_.back();
  }

 private:
  std::mutex mutex_;
  std::deque<pkg_cfg> storage_;
};

bool operator==(pkg_cfg::remote_source const &lhs, pkg_cfg::remote_source const &rhs);
bool operator==(pkg_cfg::local_source const &lhs, pkg_cfg::local_source const &rhs);
bool operator==(pkg_cfg::git_source const &lhs, pkg_cfg::git_source const &rhs);

// How two declarations of one package key relate. A fetch function carries a Lua
// closure (and per-parse cfg pointers), so two of them can be neither proven the
// same nor proven different — hence the third answer.
enum class pkg_source_match { SAME, DIFFERENT, INCOMPARABLE };

pkg_source_match bundle_source_compare(pkg_cfg::bundle_source const &lhs,
                                       pkg_cfg::bundle_source const &rhs);

// The same question over a whole source: two cfgs on one pkg_key must agree about what to
// fetch, the key holding no source. A reference-only entry names none, so it agrees.
pkg_source_match pkg_cfg_source_compare(pkg_cfg::source_t const &lhs,
                                        pkg_cfg::source_t const &rhs);

// Canonical description of where a spec's or bundle's bytes come from. This is the
// only input to its cache entry key besides identity, so every field a fetch
// actually reads belongs here: change the URL, the git ref, or the path and you get
// a different entry rather than yesterday's content under today's declaration.
//
// A local path inside the declaring project keys relative to its root, so clones and
// worktrees share it; outside, canonical absolute. A sha256-pinned file keys on the hash.
//
// A custom fetch function is the exception -- a Lua closure has no fingerprint, so
// its entries key on the file that declares it (project-relative when inside it), plus
// the options it is handed: one function drives down a different path per option set.
// Editing the function body in place still reuses the entry; move it, or bump the
// identity, to force a refetch.
std::string source_key(pkg_cfg::remote_source const &r);
std::string source_key(pkg_cfg::git_source const &g);
std::string source_key(pkg_cfg::local_source const &l);
std::string custom_fetch_source_key(pkg_cfg const &cfg);

// `submodules = true | { selectors }` on a git entry: true takes every submodule, a list
// selects by root-relative path ('!' excludes), absent or false takes none. A function is
// FETCH's and envy.fetch's alone (fetch_entry_parse), so here it throws.
std::optional<glob_filter> pkg_cfg_parse_submodules(sol::table const &table,
                                                    std::string_view context);

// A git entry's `ref` (required) and `submodules` beside its url; nullopt for any other
// scheme, where `submodules` is an error. Every shape that names a git source reads it so.
std::optional<pkg_cfg::git_source> pkg_cfg_parse_git_source(sol::table const &table,
                                                            uri_info const &info,
                                                            std::string_view context);

// Throw if `table` carries a field only a source string reads: beside a fetch function, or
// no source at all, it would select or verify nothing and say so to nobody.
void pkg_cfg_reject_source_fields(sol::table const &table, std::string_view context);

// An entry's `options`, serialized; "{}" when absent. Anything but a table throws.
std::string pkg_cfg_parse_options(sol::table const &table, std::string_view context);

// An entry's `setup`: the SETUP pairs it selects, nullopt when absent. Selection is
// explicit-only and unions across referrers, manifest and dependency entries alike.
std::optional<std::vector<std::string>> pkg_cfg_parse_setup(sol::table const &table,
                                                            std::string_view context);

// Throw if `table` carries 'platforms': it filters manifest PACKAGES entries and nothing
// else, so a dependency entry dropped it. Shared, so every such shape says it alike.
void pkg_cfg_reject_platforms(sol::table const &table, std::string_view context);

// Which declaration a fetch function belongs to. A spec is named by identity plus
// options -- one entry per option variant, each its own package; a bundle by its
// identity alone, options being a package-level idea a bundle never carries.
struct fetch_fn_query {
  enum class kind : uint8_t { SPEC, BUNDLE };

  kind what;
  std::string identity;
  std::string serialized_options{ "{}" };  // SPEC only
};

// The `source.fetch` closure `query` names, wherever this state declares it: a spec's
// DEPENDENCIES entry, an inline `bundle = {...}` table on a DEPENDENCIES or PACKAGES
// entry, a BUNDLES alias, or a subproject's BUNDLES. One scan for every
// documented shape; an entry that does not match is skipped, never an answer.
std::optional<sol::protected_function> find_fetch_function(sol::state_view lua,
                                                           fetch_fn_query const &query);

// A dependency list keys its edges by identity alone, so one list naming an identity
// twice with different options has no representable answer. Throws naming `context`
// (the declaring spec or entry). Two entries agreeing on options are fine: that is
// how one provider satisfies several product dependencies.
void pkg_cfg_reject_option_variants(std::vector<pkg_cfg *> const &deps,
                                    std::string const &context);

}  // namespace envy
