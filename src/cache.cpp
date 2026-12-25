#include "cache.h"

#include "blake3_util.h"
#include "pkg_state.h"
#include "platform.h"
#include "trace.h"
#include "tree_hash.h"
#include "tui.h"
#include "util.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <tuple>

using path = std::filesystem::path;

namespace envy {

namespace {

constexpr char kEnvyTypesFile[]{ "envy.lua" };  // a deployed envy's types, beside it
constexpr char kFetchDir[]{ "fetch" };
constexpr char kPriorFetchDir[]{ "fetched-before" };
constexpr char kWorkDir[]{ "work" };
constexpr char kFetchImportedMarker[]{ "envy-fetch-imported" };  // no verb is handed it

// Whole once the binary can run and its types sit beside it. The launchers test only that
// the binary is a non-empty executable file.
bool envy_whole(path const &binary, path const &types) {
  return platform::can_execute_file(binary) && platform::file_exists(types);
}

// Absolute, separator-consistent, and free of '.'/'..' segments. Callers compare these
// paths and print them; `operator/` alone leaves `C:\proj` / `out/.envy` mixed.
path normalized(path p) { return p.lexically_normal().make_preferred(); }

bool strictly_inside(path const &inner, path const &outer) {
  auto const rel{ inner.lexically_relative(outer) };
  return !rel.empty() && rel != "." && *rel.begin() != "..";
}

// Enough to tell, without reading it, that a file FETCH left was taken or rewritten.
struct fetched_item {
  path where;
  std::filesystem::file_type type;
  std::uintmax_t size{ 0 };
  std::filesystem::file_time_type mtime{};

  bool operator<(fetched_item const &o) const {
    return std::tie(where, type, size, mtime) < std::tie(o.where, o.type, o.size, o.mtime);
  }
};

// All of `dir`, itself included; nothing when some of it cannot be read.
std::set<fetched_item> fetched_items(path const &dir) {
  std::set<fetched_item> items;
  std::error_code ec;
  auto const add{ [&](path const &p) {
    fetched_item item{ p, std::filesystem::symlink_status(p, ec).type() };
    if (item.type == std::filesystem::file_type::regular) {
      item.size = std::filesystem::file_size(p, ec);
      if (!ec) { item.mtime = std::filesystem::last_write_time(p, ec); }
    }
    items.insert(std::move(item));
  } };
  add(dir);
  for (std::filesystem::recursive_directory_iterator it{ dir, ec }, end; !ec && it != end;
       it.increment(ec)) {
    add(it->path());
    if (ec) { break; }
  }
  return ec ? std::set<fetched_item>{} : items;
}

// `envy state clean` empties .envy/state, so markers and caches live beside it.
void require_outside_pkg_state(char const *directive,
                               path const &dir,
                               path const &manifest_dir) {
  auto const pkg_state{ normalized(pkg_state_root(manifest_dir)) };
  if (dir == pkg_state || strictly_inside(dir, pkg_state)) {
    throw_runtime_error(
        { "'@envy ", directive, "' is inside ", pkg_state, ": '", dir, "'" });
  }
}

}  // namespace

std::optional<std::string> validate_unrooted_path(std::string_view value) {
  if (value.empty()) { return "must not be empty"; }

  if (value.find('~') != std::string_view::npos) {
    return "must not contain '~'; tilde expansion was removed";
  }
  if (value.find('$') != std::string_view::npos ||
      value.find('%') != std::string_view::npos) {
    return "must not contain '$' or '%'; variable expansion was removed";
  }
  if (value[0] == '/' || value[0] == '\\') {
    return "must be relative, with no leading separator";
  }
  if (value.size() >= 2 && value[1] == ':') { return "must not name a drive"; }

  return std::nullopt;
}

std::optional<std::string> validate_project_relative_path(std::string_view value) {
  if (auto const bad{ validate_unrooted_path(value) }) { return bad; }

  // Split on both separators: the value is authored once and read on every platform, so a
  // backslash is a separator here even when std::filesystem would not treat it as one.
  for (size_t pos{ 0 }; pos <= value.size();) {
    auto const end{ value.find_first_of("/\\", pos) };
    auto const component{
      value.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos)
    };
    if (component.empty()) { return "must not contain an empty path component"; }
    if (component == "." || component == "..") {
      return "must not contain a '.' or '..' component";
    }
    if (end == std::string_view::npos) { break; }
    pos = end + 1;
  }

  return std::nullopt;
}

std::optional<cache_mode> parse_cache_mode(std::string_view value) {
  if (value == "local") { return cache_mode::LOCAL; }
  if (value == "shared") { return cache_mode::SHARED; }
  return std::nullopt;
}

std::optional<cache_mode> parse_cache_mode_override(
    std::optional<std::string> const &value) {
  if (!value) { return std::nullopt; }
  if (auto const mode{ parse_cache_mode(*value) }) { return mode; }
  throw_runtime_error(
      { kCacheModeOverrideEnv, " must be \"local\" or \"shared\", got: '", *value, "'" });
}

cache_mode resolve_cache_mode(bool local_marker,
                              bool shared_marker,
                              std::optional<cache_mode> mode_override,
                              std::optional<cache_mode> declared,
                              bool has_cache_local) {
  if (local_marker && shared_marker) {
    throw_runtime_error({ "cache: both '",
                          kCacheLocalMarker,
                          "' and '",
                          kCacheSharedMarker,
                          "' exist; envy never writes both. Delete one." });
  }
  if (local_marker) { return cache_mode::LOCAL; }
  if (shared_marker) { return cache_mode::SHARED; }
  if (mode_override) { return *mode_override; }
  if (declared) { return *declared; }
  // Naming a local tree is the declaration: a cache-local that took a second directive to
  // activate would sit in a manifest doing nothing, which is the worse trap.
  return has_cache_local ? cache_mode::LOCAL : cache_mode::SHARED;
}

std::optional<path> resolve_state_dir(std::optional<std::string> const &state_dir,
                                      path const &manifest_dir) {
  if (manifest_dir.empty()) { return std::nullopt; }
  if (!state_dir) { return normalized(manifest_dir); }

  if (auto const bad{ validate_project_relative_path(*state_dir) }) {
    throw_runtime_error({ "'@envy state-dir' ", *bad, ": '", *state_dir, "'" });
  }
  auto dir{ normalized(manifest_dir / *state_dir) };
  require_outside_pkg_state("state-dir", dir, manifest_dir);
  return dir;
}

char const *cache_root_tier_name(cache_root_tier tier) {
  switch (tier) {
    case cache_root_tier::CLI_OVERRIDE: return "--cache-root/ENVY_CACHE_ROOT";
    case cache_root_tier::MARKER: return "recorded by 'envy cache'";
    case cache_root_tier::MODE_OVERRIDE: return kCacheModeOverrideEnv;
    case cache_root_tier::DIRECTIVE: return "@envy cache-mode";
    case cache_root_tier::IMPLIED_LOCAL: return "@envy cache-local";
    case cache_root_tier::DEFAULT: return "default";
  }
  return "default";
}

void cache_announce_root_once(cache_root_resolution const &resolved,
                              std::optional<std::string> const &bin_dir) {
  // Local trees only. The user-wide cache is the default and outlives any one project, so
  // naming it told users nothing actionable and read as a warning about normal operation.
  if (resolved.mode != cache_mode::LOCAL) { return; }

  // Keyed on packages/, not the root: self-deploy makes the root before any package lands.
  // A teardown or mode switch drops packages/, so the notice comes back when it helps.
  if (std::filesystem::exists(resolved.root / "packages")) { return; }

  // tui::info, not print_stdout: log lines go to stderr (see the drain in tui.cpp), which
  // keeps `envy cache --root` parseable, and `-q` correctly silences a courtesy notice.
  tui::info("Caching packages in %s", resolved.root.string().c_str());
  tui::info("  These packages live inside the project, so deleting it deletes them.");
  tui::info("  To share one cache across all your projects, run: %s cache --shared",
            project_launcher(bin_dir).c_str());
}

std::string project_launcher(std::optional<std::string> const &bin_dir) {
  std::filesystem::path p{ "." };
  p /= bin_dir ? *bin_dir : std::string{ "bin" };
  p /= (platform::native() == platform_id::WINDOWS) ? "envy.bat" : "envy";
  return p.make_preferred().string();
}

namespace {

// Shared by resolve_cache_root and cache_validate_project_dirs so neither skips a
// validation the other performs.
struct project_trees {
  std::optional<path> state;
  path local;  // empty when no manifest was found
};

project_trees resolve_project_trees(cache_root_request const &req) {
  if (req.cache_local) {
    if (auto const bad{ validate_project_relative_path(*req.cache_local) }) {
      throw_runtime_error({ "'@envy cache-local' ", *bad, ": '", *req.cache_local, "'" });
    }
  }

  auto state{ resolve_state_dir(req.state_dir, req.manifest_dir) };
  auto local{ req.manifest_dir.empty()
                  ? path{}
                  : normalized(req.manifest_dir / (req.cache_local
                                                       ? *req.cache_local
                                                       : kDefaultCacheLocal)) };

  // Equal is the co-located teardown a project asks for by pointing both directives at one
  // tree. Strict nesting is the accident: markers under the cache root vanish with a cache
  // wipe, and a cache root under the state dir makes `state-dir` mean something else.
  if (req.state_dir && state && !local.empty() && *state != local) {
    if (strictly_inside(*state, local) || strictly_inside(local, *state)) {
      throw_runtime_error({ "'@envy state-dir' and '@envy cache-local' must not nest: '",
                            state->string(),
                            "' vs '",
                            local,
                            "'. Point them at the same directory to keep "
                            "the override markers with the cache tree." });
    }
  }

  if (req.cache_local) {
    require_outside_pkg_state("cache-local", local, req.manifest_dir);
  }

  return { std::move(state), std::move(local) };
}

path root_in_mode(path const &local_tree, cache_mode mode) {
  if (mode == cache_mode::LOCAL) {
    if (local_tree.empty()) {
      throw_runtime_error(
          { "cache: local mode needs a manifest directory to anchor to, and none was "
            "found" });
    }
    return local_tree;
  }

  if (auto def{ platform::get_default_cache_root() }) { return normalized(*def); }
  throw_runtime_error({ "cannot determine cache root" });
}

// Absolute with no '..': envy collapses '..' as text, the launchers let the OS walk it.
// SHARED always: an override is the user's own tree, so it gets the hooks.
std::optional<cache_root_resolution> override_resolution(cache_root_request const &req) {
  if (!req.cli_override) { return std::nullopt; }
  auto const &root{ *req.cli_override };
  if (!root.is_absolute()) {
    throw_runtime_error({ "cache root override must be an absolute path: '", root, "'" });
  }
  if (std::ranges::find(root, path{ ".." }) != root.end()) {
    throw_runtime_error(
        { "cache root override must not contain a '..' component: '", root, "'" });
  }
  return cache_root_resolution{ normalized(*req.cli_override),
                                cache_mode::SHARED,
                                cache_root_tier::CLI_OVERRIDE };
}

}  // namespace

void cache_validate_project_dirs(cache_root_request const &req) {
  (void)resolve_project_trees(req);
}

cache_root_resolution resolve_cache_root(cache_root_request const &req) {
  if (auto ovr{ override_resolution(req) }) { return std::move(*ovr); }

  // Without a project there is nothing to override, and no directory to anchor LOCAL to.
  auto const mode_override{ req.manifest_dir.empty()
                                ? std::nullopt
                                : parse_cache_mode_override(req.mode_override) };
  auto const trees{ resolve_project_trees(req) };

  bool local_marker{ false }, shared_marker{ false };
  if (trees.state) {
    local_marker = platform::file_exists(*trees.state / kCacheLocalMarker);
    shared_marker = platform::file_exists(*trees.state / kCacheSharedMarker);
  }

  auto const mode{ resolve_cache_mode(local_marker,
                                      shared_marker,
                                      mode_override,
                                      req.declared_mode,
                                      req.cache_local.has_value()) };

  auto const tier{ [&] {
    if (local_marker || shared_marker) { return cache_root_tier::MARKER; }
    if (mode_override) { return cache_root_tier::MODE_OVERRIDE; }
    if (req.declared_mode) { return cache_root_tier::DIRECTIVE; }
    if (req.cache_local) { return cache_root_tier::IMPLIED_LOCAL; }
    return cache_root_tier::DEFAULT;
  }() };

  return { root_in_mode(trees.local, mode), mode, tier };
}

std::optional<path> resolve_user_wide_cache_root(std::optional<path> const &cli_override) {
  // Same function as every other tier: rejected here but accepted there is two answers.
  if (auto ovr{ override_resolution({ .cli_override = cli_override }) }) {
    return std::move(ovr->root);
  }

  // nullopt, not a throw: a HOME-less box still runs a project whose cache is all in-tree.
  if (auto def{ platform::get_default_cache_root() }) { return normalized(*def); }
  return std::nullopt;
}

std::vector<path> envy_binary_candidates(cache_root_resolution const &resolved,
                                         std::optional<path> const &user_wide_root,
                                         std::string_view version,
                                         bool has_sums_pin) {
  path const rel{ path{ "envy" } / std::string{ version } / platform::exe_name("envy") };
  std::vector<path> out{ resolved.root / rel };

  // Keyed on the tier, not the mode: an override reports SHARED, so a mode test would read
  // backwards. An explicit root names one tree and must not be widened to two.
  if (resolved.tier == cache_root_tier::CLI_OVERRIDE ||
      resolved.mode != cache_mode::LOCAL || has_sums_pin || !user_wide_root) {
    return out;
  }

  if (auto candidate{ *user_wide_root / rel }; candidate != out.front()) {
    out.push_back(std::move(candidate));
  }
  return out;
}

struct cache_impl {
  path root_;
  bool read_only_{ false };
  bool root_overridden_{ false };

  path specs_dir() const { return root_ / "specs"; }
  path packages_dir() const { return root_ / "packages"; }
  path locks_dir() const { return root_ / "locks"; }

  path keyed_lock(std::string_view kind, std::string_view key) const {
    auto const digest{ blake3_hash(key.data(), key.size()) };
    return locks_dir() /
           (std::string{ kind } + "." + util_bytes_to_hex(digest.data(), 8) + ".lock");
  }

  // Whether `e`, from taking `lock`, says locks/ can't be written: another user's lock
  // file in one that can be is theirs to end.
  static bool unwritable(std::system_error const &e, path const &lock) {
    if (!cache_write_refused(e.code())) { return false; }
    if (std::error_code ec; !std::filesystem::exists(lock, ec)) { return true; }
    try {
      platform::file_lock const beside{ util_temp_sibling(lock) };
      return false;
    } catch (std::system_error const &b) { return cache_write_refused(b.code()); }
  }

  // Waits for `lock`, which work that writes takes; `why` says what does, for a cache that
  // can't be written.
  platform::file_lock lock_to_write(path const &lock,
                                    platform::file_lock::contended_cb_t on_contended,
                                    std::string const &why) const {
    try {
      std::filesystem::create_directories(locks_dir());
      return platform::file_lock{ lock, std::move(on_contended) };
    } catch (std::system_error const &e) {
      if (!unwritable(e, lock)) { throw; }
      throw_runtime_error({ why, ", and the cache is read-only: ", e.what() });
    }
  }
};

struct cache::impl : cache_impl {};

struct cache::scoped_entry_lock::impl {
  path entry_dir_;
  platform::file_lock lock_;
  path lock_path_;
  std::string pkg_identity_;
  std::chrono::steady_clock::time_point lock_acquired_time{};
  bool completed_{ false };
  bool preserve_fetch_{ false };
  std::optional<std::int64_t> source_date_;
  std::set<fetched_item> fetched_;  // empty when FETCH left something outside fetch/

  impl(path entry_dir,
       platform::file_lock lock,
       path lock_path,
       std::string pkg_identity,
       std::chrono::steady_clock::time_point lock_acquired_at)
      : entry_dir_{ std::move(entry_dir) },
        lock_{ std::move(lock) },
        lock_path_{ std::move(lock_path) },
        pkg_identity_{ std::move(pkg_identity) },
        lock_acquired_time{ lock_acquired_at } {}
};

}  // namespace envy

namespace {

envy::cache::ensure_result ensure_entry(
    envy::cache_impl &impl,
    path const &entry_dir,
    path const &lock_path,
    std::string_view pkg_identity,
    std::string_view cache_key,
    bool keep_fetch,
    envy::platform::file_lock::contended_cb_t const &on_lock_contended) {
  envy::cache::ensure_result result{ entry_dir, entry_dir / "pkg", nullptr };

  if (envy::cache::is_entry_complete(entry_dir)) {
    ENVY_TRACE(cache_hit,
               std::string(pkg_identity),
               .cache_key = std::string(cache_key),
               .pkg_path = result.pkg_path.string(),
               .fast_path = true);
    return result;
  }

  if (impl.read_only_) {  // never fetch, never wait on another envy's lock
    throw envy::cache_read_only_miss{ std::string{ pkg_identity } };
  }

  auto const lock_wait_start{ std::chrono::steady_clock::now() };
  auto lock{ impl.lock_to_write(
      lock_path,
      on_lock_contended,
      "'" + std::string{ pkg_identity } + "' " + envy::kCacheReadOnlyMissText) };
  auto const lock_acquired_at{ std::chrono::steady_clock::now() };
  auto const wait_duration_ms{ std::chrono::duration_cast<std::chrono::milliseconds>(
                                   lock_acquired_at - lock_wait_start)
                                   .count() };
  ENVY_TRACE(lock_acquired,
             std::string(pkg_identity),
             .lock_path = lock_path.string(),
             .wait_duration_ms = static_cast<std::int64_t>(wait_duration_ms));

  // A return or throw before the hand-off releases the coarse lock here (dtor), not via
  // a scoped_entry_lock; pair the acquire so lock events balance.
  auto const trace_released{ [&] {
    ENVY_TRACE(lock_released,
               std::string(pkg_identity),
               .lock_path = lock_path.string(),
               .hold_duration_ms = static_cast<std::int64_t>(
                   std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - lock_acquired_at)
                       .count()));
  } };

  if (envy::cache::is_entry_complete(entry_dir)) {
    ENVY_TRACE(cache_hit,
               std::string(pkg_identity),
               .cache_key = std::string(cache_key),
               .pkg_path = result.pkg_path.string(),
               .fast_path = false);
    trace_released();
    return result;
  }

  ENVY_TRACE(cache_miss, std::string(pkg_identity), .cache_key = std::string(cache_key));
  std::filesystem::create_directories(entry_dir);  // not sooner: a holder may drop it
  // What an earlier attempt left would ride into this payload, or describe it (a vendor
  // digest): clear it or stop. A package keeps what was fetched, for FETCH to pick from.
  auto const fetched{ [](std::filesystem::path const &name) {
    return name == envy::kFetchDir || name == envy::kPriorFetchDir ||
           name == envy::kFetchImportedMarker;
  } };
  std::vector<std::filesystem::directory_entry> const leftovers{
    std::filesystem::directory_iterator{ entry_dir },
    std::filesystem::directory_iterator{}
  };
  for (auto const &left : leftovers) {
    if (keep_fetch && fetched(left.path().filename())) { continue; }
    if (auto const ec{ envy::tree_remove_insisting(left.path()) }) {
      trace_released();
      envy::throw_runtime_error({ "cache: cannot clear ",
                                  left.path(),
                                  " left by an earlier attempt: ",
                                  ec.message() });
    }
  }
  result.lock = envy::cache::scoped_entry_lock::make(entry_dir,
                                                     std::move(lock),
                                                     lock_path,
                                                     std::string{ pkg_identity },
                                                     lock_acquired_at);
  return result;
}

}  // namespace

namespace envy {
namespace {

// To the disk, before a marker vouches for it: a power loss could keep the marker alone.
// What was only scratch may not have come away, and could be held, so it isn't touched.
void flush_entry(std::string const &identity, path const &entry_dir, bool keeps_fetch) {
  auto const start{ std::chrono::steady_clock::now() };
  platform::flush_tree(entry_dir,
                       { kWorkDir, kPriorFetchDir, keeps_fetch ? "" : kFetchDir });
  ENVY_TRACE(cache_entry_flushed,
             identity,
             .entry_dir = entry_dir.string(),
             .duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
}

// What will not come away wastes disk but fails nothing, so it warns, naming the path.
void drop_dir(std::filesystem::path const &dir, bool insist = false) {
  if (auto const ec{ insist ? tree_remove_insisting(dir)
                            : tree_remove_best_effort(dir) }) {
    tui::warn("cache: could not remove %s: %s",
              dir.string().c_str(),
              ec.message().c_str());
  }
}

}  // namespace

cache::scoped_entry_lock::scoped_entry_lock(
    path entry_dir,
    platform::file_lock lock,
    path lock_path,
    std::string pkg_identity,
    std::chrono::steady_clock::time_point lock_acquired_at)
    : m{ std::make_unique<impl>(std::move(entry_dir),
                                std::move(lock),
                                std::move(lock_path),
                                std::move(pkg_identity),
                                lock_acquired_at) } {
  // ensure_entry cleared the entry, but for what was fetched; create what is missing.
  std::filesystem::create_directories(fetch_dir());
  std::filesystem::create_directories(install_dir());
  std::filesystem::create_directories(work_dir());
  platform::mark_not_indexed(work_dir());  // prevent Indexer from holding handles
  std::filesystem::create_directories(stage_dir());
  std::filesystem::create_directories(tmp_dir());
}

cache::scoped_entry_lock::~scoped_entry_lock() {
  auto const hold_duration_ms{ std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() -
                                   m->lock_acquired_time)
                                   .count() };

  char const *disposition{ "kept_partial" };

  if (m->completed_) {
    disposition = "completed";
  } else {
    std::error_code ec;  // a directory that cannot be read counts as in use
    bool const unused{ std::filesystem::is_empty(install_dir(), ec) &&
                       std::filesystem::is_empty(fetch_dir(), ec) &&
                       !std::filesystem::exists(prior_fetch_dir(), ec) &&
                       !is_fetch_imported() };

    drop_dir(install_dir());
    drop_dir(work_dir());

    if (unused) {
      disposition = "cleaned_failure";
      drop_dir(m->entry_dir_);
    }
  }

  ENVY_TRACE(cache_entry_finalized,
             m->pkg_identity_,
             .entry_dir = m->entry_dir_.string(),
             .disposition = disposition);
  ENVY_TRACE(lock_released,
             m->pkg_identity_,
             .lock_path = m->lock_path_.string(),
             .hold_duration_ms = static_cast<std::int64_t>(hold_duration_ms));
}

cache::scoped_entry_lock::ptr_t cache::scoped_entry_lock::make(
    path entry_dir,
    platform::file_lock lock_handle,
    path lock_path,
    std::string pkg_identity,
    std::chrono::steady_clock::time_point lock_acquired_at) {
  return ptr_t{ new scoped_entry_lock{ std::move(entry_dir),
                                       std::move(lock_handle),
                                       std::move(lock_path),
                                       std::move(pkg_identity),
                                       lock_acquired_at } };
}

cache::path cache::scoped_entry_lock::install_dir() const { return m->entry_dir_ / "pkg"; }

void cache::scoped_entry_lock::mark_install_complete() {
  drop_dir(work_dir());
  drop_dir(prior_fetch_dir());
  // `envy export` archives a finished entry's fetch/ as what FETCH supplied, so it holds
  // exactly that, or is not kept.
  auto const now{ m->preserve_fetch_ ? fetched_items(fetch_dir())
                                     : std::set<fetched_item>{} };
  auto const &was{ m->fetched_ };
  bool const keeps_fetch{ !was.empty() && std::includes(now.begin(),
                                                        now.end(),
                                                        was.begin(),
                                                        was.end()) };
  if (keeps_fetch) {
    for (auto const &item : now) {
      if (!was.contains(item)) { drop_dir(item.where); }
    }
  } else {
    if (m->preserve_fetch_) { tui::debug("cache: fetch/ lacks what FETCH supplied"); }
    // On Windows, Defender or Search Indexer may still be scanning fresh downloads.
    drop_dir(fetch_dir(), true);
  }
  // Renamed in whole: it is believed once it exists, and its date is read without a lock.
  path const unfinished{ util_temp_sibling(m->entry_dir_ / "envy-complete",
                                           "envy-complete.") };
  platform::touch_file(unfinished,
                       m->source_date_ ? std::to_string(*m->source_date_) : "");
  flush_entry(m->pkg_identity_, m->entry_dir_, keeps_fetch);
  platform::atomic_rename(unfinished, m->entry_dir_ / "envy-complete");
  m->completed_ = true;
}

void cache::scoped_entry_lock::mark_preserve_fetch() { m->preserve_fetch_ = true; }

std::optional<std::int64_t> &cache::scoped_entry_lock::source_date() {
  return m->source_date_;
}

void cache::scoped_entry_lock::mark_fetch_imported() {
  flush_entry(m->pkg_identity_, m->entry_dir_, true);
  platform::touch_file(m->entry_dir_ / kFetchImportedMarker);
}

bool cache::scoped_entry_lock::is_fetch_imported() const {
  std::error_code ec;
  return std::filesystem::exists(m->entry_dir_ / kFetchImportedMarker, ec);
}

bool cache::scoped_entry_lock::use_fetch_import() {
  std::error_code ec;
  path const marker{ m->entry_dir_ / kFetchImportedMarker };
  bool const imported{ std::filesystem::remove(marker, ec) };
  if (ec) { throw_runtime_error({ "cannot invalidate ", marker, ": ", ec.message() }); }
  return imported;
}

void cache::scoped_entry_lock::mark_fetched() {
  std::error_code ec;  // a directory that cannot be read counts as in use
  auto items{ fetched_items(fetch_dir()) };
  // A clone goes to stage/, and a FETCH that committed nothing may have left it in tmp/.
  if (std::filesystem::is_empty(stage_dir(), ec) &&
      (items.size() > 1 || std::filesystem::is_empty(tmp_dir(), ec))) {
    m->fetched_ = std::move(items);
  }
}

cache::path cache::scoped_entry_lock::stage_dir() const { return work_dir() / "stage"; }
cache::path cache::scoped_entry_lock::fetch_dir() const {
  return m->entry_dir_ / kFetchDir;
}
cache::path cache::scoped_entry_lock::prior_fetch_dir() const {
  return m->entry_dir_ / kPriorFetchDir;
}
cache::path cache::scoped_entry_lock::work_dir() const { return m->entry_dir_ / kWorkDir; }
cache::path cache::scoped_entry_lock::tmp_dir() const { return work_dir() / "tmp"; }

cache::cache(path root) : m{ std::make_unique<impl>() } { m->root_ = std::move(root); }

cache::~cache() = default;

path const &cache::root() const { return m->root_; }

void cache::set_read_only(bool read_only) { m->read_only_ = read_only; }
bool cache::read_only() const { return m->read_only_; }

void cache::set_root_overridden(bool overridden) { m->root_overridden_ = overridden; }

bool cache::root_overridden() const { return m->root_overridden_; }

bool cache_write_refused(std::error_code const &ec) {
  constexpr int kSharingViolation{ 32 };  // MSVC calls it permission_denied too
  if (ec == std::error_code{ kSharingViolation, std::system_category() }) { return false; }
  return ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted ||
         ec == std::errc::read_only_file_system;
}

cache_read_only_miss::cache_read_only_miss(std::string identity)
    : std::runtime_error{ "'" + identity + "' " + kCacheReadOnlyMissText },
      identity_{ std::move(identity) } {}

bool cache::is_entry_complete(path const &entry_dir) {
  return platform::file_exists(entry_dir / "envy-complete");
}

std::optional<std::int64_t> cache::entry_source_date(path const &entry_dir) {
  std::ifstream marker{ entry_dir / "envy-complete" };
  std::int64_t date{};
  return marker >> date ? std::optional{ date } : std::nullopt;
}

std::string cache::key(std::string_view identity,
                       std::string_view platform,
                       std::string_view arch,
                       std::string_view hash_prefix) {
  std::ostringstream s;
  s << identity << '-' << platform << '-' << arch << "-blake3-" << hash_prefix;
  return s.str();
}

std::string cache::entry_label(std::string_view display) {
  std::string slug;
  for (char const c : display) {
    if (util_ascii_is_alnum(c) || c == '.' || c == '-' || c == '_') {
      slug += c;
    } else if (!slug.empty() && slug.back() != '-') {
      slug += '-';
    }
  }
  std::string_view s{ slug };
  s = s.substr(std::min(s.find_first_not_of("-."), s.size())).substr(0, 32);
  return std::string{ s.substr(0, s.find_last_not_of("-.") + 1) };  // npos + 1 == 0
}

path cache::compute_pkg_path(std::string_view identity,
                             std::string_view label,
                             std::string_view platform,
                             std::string_view arch,
                             std::string_view hash_prefix) const {
  std::string const dir{ [&] {
    std::string d{ identity };
    if (std::string const slug{ entry_label(label) }; !slug.empty()) {
      d.insert(std::min(d.find('@'), d.size()), "~" + slug);  // '~' never in an identity
    }
    return d;
  }() };
  std::ostringstream oss;
  oss << platform << '-' << arch << "-blake3-" << hash_prefix;
  return m->packages_dir() / dir / oss.str() / "pkg";
}

cache::ensure_result cache::ensure_pkg(
    std::string_view identity,
    std::string_view label,
    std::string_view platform,
    std::string_view arch,
    std::string_view hash_prefix,
    envy::platform::file_lock::contended_cb_t on_lock_contended) {
  if (!util_is_safe_path_component(identity)) {
    throw_runtime_error({ "cache: invalid package identity: '", identity, "'" });
  }
  path const pkg_path{ compute_pkg_path(identity, label, platform, arch, hash_prefix) };
  path const entry_dir{ pkg_path.parent_path() };
  auto const k{ key(identity, platform, arch, hash_prefix) };

  std::ostringstream lock_oss;
  lock_oss << "packages." << k << ".lock";
  std::string const lock_name{ lock_oss.str() };

  return ensure_entry(*m,
                      entry_dir,
                      m->locks_dir() / lock_name,
                      identity,
                      k,
                      true,
                      on_lock_contended);
}

cache::ensure_result cache::ensure_spec(
    std::string_view identity,
    std::string_view source_key,
    envy::platform::file_lock::contended_cb_t on_lock_contended) {
  if (!util_is_safe_path_component(identity)) {
    throw_runtime_error({ "cache: invalid spec identity: '", identity, "'" });
  }
  auto const digest{ blake3_hash(source_key.data(), source_key.size()) };
  std::string const id{ identity };
  std::string const source_slug{ "blake3-" + util_bytes_to_hex(digest.data(), 8) };
  return ensure_entry(*m,
                      m->specs_dir() / id / source_slug,
                      m->locks_dir() / ("spec." + id + "." + source_slug + ".lock"),
                      identity,
                      id + "-" + source_slug,
                      false,  // a spec's or a bundle's fetch/ is never reused
                      on_lock_contended);
}

std::optional<platform::file_lock> cache::lock_install(
    path const &manifest,
    bool wait,
    platform::file_lock::contended_cb_t on_contended) {
  path const lock{ m->keyed_lock("install",
                                 util_normalized_path(util_canonical_path(manifest))) };
  try {
    std::filesystem::create_directories(m->locks_dir());
    return wait ? platform::file_lock{ lock, std::move(on_contended) }
                : platform::file_lock::try_acquire(lock);
  } catch (std::system_error const &e) {
    if (!impl::unwritable(e, lock)) { throw; }
    tui::debug("cache: read-only, so no install lock: %s", e.what());
    return std::nullopt;
  }
}

platform::file_lock cache::lock_setup(std::string const &package,
                                      std::string const &pair,
                                      platform::file_lock::contended_cb_t on_contended) {
  return m->lock_to_write(m->keyed_lock("setup", package + "|setup:" + pair),
                          std::move(on_contended),
                          "SETUP." + pair + " of " + package + " has to run");
}

cache::envy_ensure_result cache::ensure_envy(std::string_view version) {
  path const envy_dir{ m->root_ / "envy" / std::string{ version } };
  path const binary_path{ envy_dir / platform::exe_name("envy") };
  path const types_path{ envy_dir / kEnvyTypesFile };

  if (envy_whole(binary_path, types_path)) {
    return { envy_dir, binary_path, types_path, true, std::nullopt };
  }

  std::filesystem::create_directories(m->locks_dir());
  platform::file_lock lock{ m->locks_dir() /
                            ("envy." + std::string{ version } + ".lock") };

  // Re-check after lock (another process may have completed)
  if (envy_whole(binary_path, types_path)) {
    return { envy_dir, binary_path, types_path, true, std::nullopt };
  }

  std::filesystem::create_directories(envy_dir);

  return { envy_dir, binary_path, types_path, false, std::move(lock) };
}

std::optional<path> cache::envy_installed(std::string_view version) const {
  path const envy_dir{ m->root_ / "envy" / std::string{ version } };
  path binary{ envy_dir / platform::exe_name("envy") };
  if (!envy_whole(binary, envy_dir / kEnvyTypesFile)) { return std::nullopt; }
  return binary;
}

}  // namespace envy
