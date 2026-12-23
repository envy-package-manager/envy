#pragma once

#include "cache.h"
#include "package_depot.h"
#include "pkg_cfg.h"
#include "shell.h"
#include "sol_util.h"
#include "util.h"
#include "vendor.h"

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace envy {

// @envy metadata parsed from comment headers in manifest
struct envy_meta {
  int schema{ 0 };                     // @envy schema "N" (0 = absent)
  std::optional<std::string> version;  // @envy version "x.y.z"
  // Relative literals, both anchored to the manifest's directory. No expansion: `~`,
  // `$VAR` and `%VAR%` are rejected, which is what lets both launchers and both binary
  // paths implement one resolution rule identically.
  std::optional<std::string> cache_local;         // @envy cache-local "out/.envy"
  std::optional<std::string> state_dir;           // @envy state-dir "out/.envy"
  std::optional<cache_mode> declared_cache_mode;  // @envy cache-mode "local"/"shared"
  std::optional<std::string> mirror;              // @envy mirror "https://..."
  std::optional<std::string> sha256sums;  // @envy sha256sums "<64 hex of SHA256SUMS>"
  std::optional<std::string> bin;         // @envy bin "relative/path/to/bin"
  std::optional<bool> root;               // @envy root "true"/"false"
  std::optional<std::string> platforms;   // @envy platforms; parsed where it's used
  std::vector<std::string> unknown;       // keys this envy doesn't know, in header order
  std::filesystem::path source;           // the file parsed, for messages; empty if none

  // Gathers the cache-root tiers this manifest contributes, so callers resolve once
  // instead of picking fields apart at each site.
  cache_root_request cache_request(std::optional<std::filesystem::path> cli_override,
                                   std::filesystem::path const &manifest_dir) const;

  // Throws, naming `cmd`, when `platforms` leaves out this host's OS: a project refuses
  // work on an OS it doesn't serve. Absent, or a value this envy can't read, passes.
  void require_host(std::string_view cmd) const;

  // Throws on an unknown key when `version` pins this release (a typo); else, or in a
  // 0.0.0 dev build, warns. Call only once no re-exec will follow.
  void report_unknown(std::string_view self_version) const;
};

// The bin dir of the project at `root`, canonical; empty without '@envy bin', or while it
// does not exist.
std::filesystem::path envy_meta_bin_dir(std::filesystem::path const &root,
                                        envy_meta const &meta);

// Parse the @envy header, which ends at the first line of code; errors name `source`.
// Throws on a malformed or repeated directive, or a value its key or the grammar refuses.
envy_meta parse_envy_meta(std::string_view content,
                          std::filesystem::path const &source = {});

// Why readers could see a directive value differently, or null: empty, padded, non-ASCII,
// or holding '!' (envy.bat expands it) or '"'. Writers check it too.
char const *envy_directive_value_problem(std::string_view value);

// Where one '@envy' directive sits in the manifest bytes: [value_begin, value_end) spans
// the bytes between its quotes, [line_begin, line_end) the line itself.
struct envy_directive_span {
  size_t line_begin{};
  size_t line_end{};  // index of the '\n' (or EOF): a CRLF line's '\r' is inside the span
  size_t value_begin{};
  size_t value_end{};
};

// Locate a header directive by key, sharing parse_envy_meta's grammar and header-end rule.
// nullopt if absent; throws where parse_envy_meta's grammar does.
std::optional<envy_directive_span> find_envy_directive(std::string_view content,
                                                       std::string_view key);

// A manifest found on disk: its bytes, read once, and the '@envy' header parsed from them;
// load() takes `content` rather than reopening. Not nested, so cmd.h can declare it.
struct manifest_discovery {
  std::filesystem::path path;
  envy_meta meta;
  std::vector<unsigned char> content;
};

// One COMMANDS entry (docs/project-commands.md): what a bin-dir name runs instead of, or
// besides, a product.
struct project_command {
  struct product {};   // no `run`: the product of the same name
  struct function {};  // called per run; read back from COMMANDS then
  using run_t = std::variant<product,
                             std::vector<std::string>,  // argv, placeholders intact
                             function,
                             std::string>;  // a script in the manifest's shell
  struct install_all {};
  using install_t = std::variant<std::monostate,  // the closure of what it names
                                 install_all,     // all of `envy install`
                                 std::vector<std::string>>;  // `install <query...>`

  std::string name;
  run_t run;
  install_t install;
  std::vector<std::pair<std::string, std::string>> env;  // by name; `{{x}}` intact
  std::optional<std::string> cwd;                        // relative: the project root
  std::vector<std::string> platforms;                    // empty: every one
};

// The argv `c` runs, placeholders intact: `fn_argv` for a function's, which only a run
// knows; `{{name}}` without `run`; none for a script.
std::vector<std::string> project_command_argv(project_command const &c,
                                              std::vector<std::string> const &fn_argv);
// The texts of `c` that may name products: its argv, its script, its env values.
std::vector<std::string> project_command_texts(project_command const &c,
                                               std::vector<std::string> const &fn_argv);

// The entry `query` names -- a name, a partial identity or a whole one -- of those `on`
// admits; null when only other platforms' match. Throws "<what>: query 'q' not found in
// manifest", or ambiguous, naming each.
pkg_cfg const *manifest_match_query(std::vector<pkg_cfg *> const &packages,
                                    std::string const &query,
                                    std::string_view what,
                                    platform_target on);

struct manifest : unmovable {
  // PACKAGE_DEPOTS entry: plain URI, or FETCH function with optional package
  // DEPENDS (identities resolved against this manifest's PACKAGES).
  struct depot_uri {
    std::string url;
  };
  struct depot_fetch_fn {
    std::vector<std::string> depends;
    size_t lua_index{ 0 };  // 1-based index into the PACKAGE_DEPOTS global
  };
  using depot_source = std::variant<depot_uri, depot_fetch_fn>;

  // FETCH functions return depot manifest text (or a path to it — the caller
  // disambiguates) or an explicit entries table.
  using depot_fetch_result = std::variant<std::string, std::vector<depot_entry>>;

  std::vector<pkg_cfg *> packages;
  std::vector<depot_source> package_depots;
  std::filesystem::path manifest_path;
  std::filesystem::path project_root;  // canonical; root's envy.PROJECT_ROOT, SETUP cwd
  envy_meta meta;
  // Hex digest of every file the load ran: these bytes, then each envy.subproject's path
  // and bytes in load order.
  std::string inputs_digest;

  // Where `vendor = true` entries land, relative to this manifest. No default: an entry
  // that needs it and does not find it is an error naming that entry.
  std::optional<std::string> vendor_root;

  // COMMANDS, by name: the root's only -- a subproject's is inert until the root takes it.
  std::vector<project_command> commands;

  project_command const *find_command(std::string_view name) const;

  // Calls COMMANDS[name]'s run function with `args` under the manifest Lua lock: the argv
  // it returns, placeholders intact, held to a list's rules.
  std::vector<std::string> call_command_fn(std::string const &name,
                                           std::vector<std::string> const &args) const;

  // Resolved and collision-free, or throws. Covers every host-matching PACKAGES entry,
  // not a command's targets, so two installs cannot each pass while colliding.
  vendor_plan resolve_vendor_plan() const;

  manifest() = default;

  // Anchor precedence: explicit_path (this file, no walk), then project_dir, then the
  // CWD. nearest=true stops at the first envy.lua. Absolute path, or throws.
  static std::filesystem::path find_manifest_path(
      std::optional<std::filesystem::path> const &explicit_path,
      bool nearest,
      std::optional<std::filesystem::path> const &project_dir = std::nullopt);

  // Discover manifest by walking up from start_dir. When nearest=true, return the first
  // envy.lua found immediately instead of walking to the root manifest.
  static std::optional<manifest_discovery> discover(
      bool nearest,
      std::filesystem::path const &start_dir);

  // Where the upward walk starts: project_dir canonicalized, else the CWD.
  static std::filesystem::path discovery_start_dir(
      std::optional<std::filesystem::path> const &project_dir);

  // Which project a command settled on, and what anchored it. A caller that walks with
  // discover() itself reports here; discover() also probes (deploy's bin-dir round trip),
  // and a probe must not claim to be the command's answer.
  static void trace_resolved(std::filesystem::path const &path,
                             std::filesystem::path const &anchor,
                             char const *mode,
                             bool nearest);

  // Bytes and '@envy' header, executing nothing: the cache root, the re-exec and
  // self-deploy come from that header, and a manifest may need the cache they pick.
  static manifest_discovery find_and_discover(
      std::optional<std::filesystem::path> const &explicit_path,
      bool nearest = false,
      std::optional<std::filesystem::path> const &project_dir = std::nullopt);

  // `c` backs envy.loadenv_bundle, which fetches mid-global-scope. Null when the
  // caller has no cache; the manifest then says so by name.
  static std::unique_ptr<manifest> load(std::filesystem::path const &manifest_path,
                                        cache *c = nullptr);
  static std::unique_ptr<manifest> load(std::vector<unsigned char> const &content,
                                        std::filesystem::path const &manifest_path,
                                        cache *c = nullptr);
  static std::unique_ptr<manifest> load(char const *script,
                                        std::filesystem::path const &manifest_path,
                                        cache *c = nullptr);

  // Parse the DEFAULT_SHELL global. Value forms (ENVY_SHELL constant, custom shell
  // table) resolve here; a function — bare, or the SHELL field of a
  // {DEPENDS, SHELL} table — only records that it must be evaluated later.
  // Returns a decl with no value and no depends when DEFAULT_SHELL is absent.
  default_shell_decl get_default_shell() const;

  // Execute the DEFAULT_SHELL function under the manifest Lua lock with `phase_ctx`
  // installed, so envy.product/envy.package resolve against the caller's consumer.
  // Throws on Lua error or an unusable return value.
  default_shell_value run_default_shell_fn(void *phase_ctx) const;

  // Execute bundle custom fetch function from BUNDLES table
  // Sets up phase context, executes fetch function, cleans up
  // Returns nullopt if bundle not found or has no custom fetch
  // Returns error message string on failure, nullopt on success
  std::optional<std::string> run_bundle_fetch(std::string const &bundle_identity,
                                              void *phase_ctx,
                                              std::filesystem::path const &tmp_dir) const;

  // Execute PACKAGE_DEPOTS[lua_index].FETCH(ctx) under the manifest Lua lock.
  // `deps` (identity → pkg_path) populates ctx.deps; ctx.tmp_dir = tmp_dir.
  // Throws on Lua error or an invalid return shape.
  depot_fetch_result run_depot_fetch(
      size_t lua_index,
      void *phase_ctx,
      std::filesystem::path const &tmp_dir,
      std::vector<std::pair<std::string, std::string>> const &deps) const;

 private:
  mutable std::mutex lua_mutex_;  // Protects lua_ access from concurrent threads
  sol_state_ptr lua_;
};

}  // namespace envy
