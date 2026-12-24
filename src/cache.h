#pragma once

#include "platform.h"
#include "util.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace envy {

// Which tree a project's packages live in: its own, or the user-wide one.
enum class cache_mode { LOCAL, SHARED };

// Zero-byte markers under the state dir. Existence is the whole signal -- no contents to
// read, so bash's `[[ -f ]]`, cmd's `if exist` and `fs::exists` cannot disagree the way
// three line-readers would over CRLF, a trailing space, or an empty file.
inline constexpr char kCacheLocalMarker[]{ ".envy-cache-local" };
inline constexpr char kCacheSharedMarker[]{ ".envy-cache-shared" };

// Where a local tree goes when '@envy cache-local' is absent but local mode was asked for
// -- by '@envy cache-mode "local"' or by `envy cache --local`. Also the entry .luarc.json
// lists for a local checkout, so it lives here rather than in one .cpp.
inline constexpr char kDefaultCacheLocal[]{ ".envy/cache" };

// One user's mode for every project they haven't run `envy cache --local/--shared` in.
inline constexpr char kCacheModeOverrideEnv[]{ "ENVY_CACHE_MODE_OVERRIDE" };

// "local" or "shared", exactly; nullopt for anything else.
std::optional<cache_mode> parse_cache_mode(std::string_view value);

// kCacheModeOverrideEnv's value as a mode; throws, naming the variable, on a bad one.
std::optional<cache_mode> parse_cache_mode_override(
    std::optional<std::string> const &value);

// The mode tier, kept pure so it is exhaustively unit-testable without touching the
// filesystem: callers stat the two markers and pass what they found. `mode_override` is
// the user's ENVY_CACHE_MODE_OVERRIDE, `declared` '@envy cache-mode', `has_cache_local`
// whether '@envy cache-local' is present -- naming a local tree implies wanting it, or the
// directive would be inert. Throws when both markers exist, a state envy never writes.
cache_mode resolve_cache_mode(bool local_marker,
                              bool shared_marker,
                              std::optional<cache_mode> mode_override,
                              std::optional<cache_mode> declared,
                              bool has_cache_local);

// Rejects a value that is not anchored on the manifest: empty, a drive letter, a leading
// separator, or a '~'/'$'/'%' from the removed expansion syntax. Returns the reason, or
// nullopt when valid. Guards '@envy bin', where '.' and '..' components stay legal --
// deploy judges those, root-aware, since a non-root manifest's bin dir may sit above it.
std::optional<std::string> validate_unrooted_path(std::string_view value);

// validate_unrooted_path, plus: every component non-empty and neither '.' nor '..'.
// Guards '@envy cache-local' and '@envy state-dir': both name a subdirectory of the
// project, so anything else is either an escape or a stale absolute path from the removed
// cache-posix/cache-win directives.
std::optional<std::string> validate_project_relative_path(std::string_view value);

// Everything the cache root depends on, gathered at one call site so a process resolves
// once and threads the answer through.  Resolving per-consumer let a concurrent
// `envy cache --local` land between two resolutions and send one process looking for its
// binary in one tree while it installed packages into another.
struct cache_root_request {
  std::optional<std::filesystem::path> cli_override;  // --cache-root / ENVY_CACHE_ROOT
  std::optional<std::string> mode_override;           // ENVY_CACHE_MODE_OVERRIDE
  std::optional<std::string> cache_local;             // @envy cache-local
  std::optional<cache_mode> declared_mode;            // @envy cache-mode
  std::optional<std::string> state_dir;               // @envy state-dir
  std::filesystem::path manifest_dir;                 // empty when no manifest was found
};

// Names the tier that decided, for `envy cache` and the first-run notice.
enum class cache_root_tier {
  CLI_OVERRIDE,
  MARKER,
  MODE_OVERRIDE,
  DIRECTIVE,
  IMPLIED_LOCAL,
  DEFAULT
};

struct cache_root_resolution {
  std::filesystem::path root;
  cache_mode mode{ cache_mode::SHARED };
  cache_root_tier tier{ cache_root_tier::DEFAULT };
};

// Resolves to an absolute, lexically-normal path or throws.  A `cache-local` tree anchors
// to `manifest_dir`, never the cwd, so one manifest names one tree from every working
// directory.  Normalization is not cosmetic: `operator/` leaves `C:\proj` / `out/.envy` as
// `C:\proj\out/.envy`, which no launcher would ever print.
cache_root_resolution resolve_cache_root(cache_root_request const &req);

// Checks '@envy cache-local' and 'state-dir' as resolution does, whatever override is set.
void cache_validate_project_dirs(cache_root_request const &req);

// The override, else the platform default; nullopt when neither is determinable. A local
// project may *read* this tree for a binary to run, but never writes to it.
std::optional<std::filesystem::path> resolve_user_wide_cache_root(
    std::optional<std::filesystem::path> const &cli_override);

// Paths to try, in order, for `version`'s envy binary; pure, so the caller stats them. The
// second is LOCAL-only and pin-free -- the fast path never re-hashes -- and never inverts.
std::vector<std::filesystem::path> envy_binary_candidates(
    cache_root_resolution const &resolved,
    std::optional<std::filesystem::path> const &user_wide_root,
    std::string_view version,
    bool has_sums_pin);

// Absolute path of the state dir holding the override markers, or nullopt when no
// manifest is in hand.  Defaults to the manifest's own directory rather than to `.envy`:
// the default local tree is `.envy/cache`, so a `.envy` state dir would put a user's "use
// the shared cache" marker *inside* the tree they just opted out of, and `rm -rf .envy`
// would silently revert them and refetch everything.
std::optional<std::filesystem::path> resolve_state_dir(
    std::optional<std::string> const &state_dir,
    std::filesystem::path const &manifest_dir);

// Human-readable tier name for `envy cache`'s report line.
char const *cache_root_tier_name(cache_root_tier tier);

// Says where packages are about to land, once, while the resolved tree still holds none --
// so a user learns before gigabytes arrive rather than after. Local trees only: the
// user-wide cache is the default and survives the project, so announcing it was noise.
// Goes to stderr, keeping `envy cache --root` machine-readable, and is never a prompt: a
// prompt would hang CI and non-TTY stdin. No state records that it was shown; the absence
// of the cache's packages/ directory is the trigger, which makes it self-limiting and
// correctly brings it back after a teardown or a mode switch. `bin_dir` is '@envy bin', so
// the suggested command matches the project's own layout.
void cache_announce_root_once(cache_root_resolution const &resolved,
                              std::optional<std::string> const &bin_dir);

// The bin dir's launcher as typed from the project root, native name and separator:
// ./tools/envy, or .\tools\envy.bat on Windows, where cmd.exe runs only the latter.
std::string project_launcher(std::optional<std::string> const &bin_dir);

// What a read-only cache throws instead of locking an incomplete entry to fill it; the
// message carries kCacheReadOnlyMissText through the engine's string-only failure path.
inline constexpr char kCacheReadOnlyMissText[]{ "is not in the cache" };
class cache_read_only_miss : public std::runtime_error {
 public:
  explicit cache_read_only_miss(std::string identity);
  std::string const &identity() const { return identity_; }

 private:
  std::string identity_;
};

// Whether `ec` is what a cache its user may only read answers a write with: one baked into
// an image, mounted read-only, or another user's. A full or broken disk is none of these.
bool cache_write_refused(std::error_code const &ec);

class cache : unmovable {
 public:
  using path = std::filesystem::path;

  class scoped_entry_lock : unmovable {
   public:
    using ptr_t = std::unique_ptr<scoped_entry_lock>;

    static ptr_t make(path entry_dir,
                      platform::file_lock lock,
                      path lock_path,
                      std::string pkg_identity,
                      std::chrono::steady_clock::time_point lock_acquired_at);
    ~scoped_entry_lock();

    // A finished entry's last use: drops work/ and fetch/, then creates envy-complete.
    // Throws if it cannot, and the destructor treats the entry as failed.
    void mark_install_complete();
    void mark_fetch_imported();  // fetch/ now holds everything FETCH would supply
    bool is_fetch_imported() const;
    bool use_fetch_import();     // is_fetch_imported, once: a failed build fetches again
    void mark_fetched();         // FETCH is done, and fetch/ holds what it holds
    void mark_preserve_fetch();  // before completing: keep that, if it is all still there

    // The newest date upstream gave what was unpacked here; kept with the finished entry.
    std::optional<std::int64_t> &source_date();

    path install_dir() const;
    path stage_dir() const;
    path fetch_dir() const;
    path prior_fetch_dir() const;  // earlier attempts' files, until the entry completes
    path work_dir() const;
    path tmp_dir() const;

   private:
    scoped_entry_lock(path entry_dir,
                      platform::file_lock lock,
                      path lock_path,
                      std::string pkg_identity,
                      std::chrono::steady_clock::time_point lock_acquired_at);

    struct impl;
    std::unique_ptr<impl> m;
  };

  explicit cache(path root);
  ~cache();

  path const &root() const;

  // A read-only cache answers hits and throws cache_read_only_miss for anything else, so
  // a caller on the prompt path (activation) never fetches and never blocks on a lock.
  void set_read_only(bool read_only);
  bool read_only() const;

  // Whether --cache-root/ENVY_CACHE_ROOT chose the root, which a launcher can't infer.
  void set_root_overridden(bool overridden);
  bool root_overridden() const;

  struct ensure_result {
    path entry_path;                // entry directory containing metadata and pkg/
    path pkg_path;                  // entry_path / "pkg"
    scoped_entry_lock::ptr_t lock;  // if present, lock held for installation
  };

  // `on_lock_contended` fires when another envy holds this entry and this call is about to
  // block on it for however long that takes. See tui_actions::lock_wait_spinner.
  // `label` is the spec's DISPLAY: never keyed, slugged into the dir name for humans.
  ensure_result ensure_pkg(std::string_view identity,
                           std::string_view label,
                           std::string_view platform,
                           std::string_view arch,
                           std::string_view hash_prefix,
                           platform::file_lock::contended_cb_t on_lock_contended = {});

  // packages/<ns.name>[~<entry_label(label)>]@<rev>/<platform>-<arch>-blake3-<hash>/pkg
  // '~': RFC 3986 unreserved, so depot URLs carry it verbatim (S3 reads '+' as a space).
  path compute_pkg_path(std::string_view identity,
                        std::string_view label,
                        std::string_view platform,
                        std::string_view arch,
                        std::string_view hash_prefix) const;

  // `source_key` canonically describes where the spec's bytes come from -- URL and
  // sha256, git URL and ref, local path. It is part of the entry key, so a spec
  // redeclared against a different source lands in a different entry instead of
  // silently reusing the old one: a complete entry is never revalidated, and
  // identity alone does not pin content.
  ensure_result ensure_spec(std::string_view identity,
                            std::string_view source_key,
                            platform::file_lock::contended_cb_t on_lock_contended = {});

  struct envy_ensure_result {
    path envy_dir;                            // $CACHE/envy/$VERSION/
    path binary_path;                         // envy_dir / "envy" (or "envy.exe")
    path types_path;                          // envy_dir / "envy.lua"
    bool already_cached;                      // true if the deploy is already whole
    std::optional<platform::file_lock> lock;  // held while !already_cached
  };

  // Check/prepare envy version directory in cache.
  // If binary+types already exist, returns already_cached=true.
  // Otherwise acquires lock, creates directories, returns already_cached=false
  // with lock held so caller can deploy.
  envy_ensure_result ensure_envy(std::string_view version);

  // Held by an install of `manifest` for its run; one per manifest, whatever the cache
  // entries. With `wait` false it never waits: empty while another install holds it.
  // nullopt when the cache can't be written: what it holds whole installs all the same.
  std::optional<platform::file_lock> lock_install(
      path const &manifest,
      bool wait,
      platform::file_lock::contended_cb_t on_contended = {});

  // Held while a SETUP pair of `package` (its key) runs.
  platform::file_lock lock_setup(std::string const &package,
                                 std::string const &pair,
                                 platform::file_lock::contended_cb_t on_contended = {});

  // The envy `version` binary here if its deploy is whole, else nullopt; takes no lock.
  std::optional<std::filesystem::path> envy_installed(std::string_view version) const;

  static bool is_entry_complete(std::filesystem::path const &entry_dir);

  // The finished entry's scoped_entry_lock::source_date().
  static std::optional<std::int64_t> entry_source_date(path const &entry_dir);

  // DISPLAY text slugged to a path-safe label: runs outside [A-Za-z0-9._-] become one '-',
  // edge '-'/'.' trimmed, 32 bytes max. Idempotent, so an archive's label round-trips.
  static std::string entry_label(std::string_view display);

  // Canonical cache key: identity-platform-arch-blake3-hash_prefix
  static std::string key(std::string_view identity,
                         std::string_view platform,
                         std::string_view arch,
                         std::string_view hash_prefix);

 private:
  struct impl;
  std::unique_ptr<impl> m;
};

}  // namespace envy
