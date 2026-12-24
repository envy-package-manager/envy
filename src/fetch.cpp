#include "fetch.h"

#include "aws_util.h"
#include "fetch_error.h"
#include "fetch_git.h"
#include "fetch_http.h"
#include "libgit2_util.h"
#include "parallel.h"
#include "platform.h"
#include "trace.h"
#include "tree_hash.h"
#include "tui.h"
#include "util.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace envy {
namespace {

// Per fetch() call: each holds a socket and an open file, and servers throttle floods.
constexpr unsigned kMaxTransfers{ 16 };

std::filesystem::path prepare_destination(std::filesystem::path destination) {
  if (destination.empty()) {
    throw std::invalid_argument("fetch: destination path is empty");
  }

  if (!destination.is_absolute()) { destination = std::filesystem::absolute(destination); }
  destination = destination.lexically_normal();

  if (auto const parent{ destination.parent_path() }; !parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      throw_runtime_error(
          { "fetch: failed to create destination parent: ", parent, ": ", ec.message() });
    }
  }

  return destination;
}

std::filesystem::path resolve_file_path(
    std::string const &canonical_path,
    std::optional<std::filesystem::path> const &file_root) {
  std::filesystem::path source{ canonical_path };
  return std::filesystem::absolute(source.is_relative() && file_root ? *file_root / source
                                                                     : source)
      .lexically_normal();
}

fetch_result fetch_local_file(std::string const &canonical_path,
                              std::filesystem::path const &destination,
                              std::optional<std::filesystem::path> const &file_root) {
  auto const named{ resolve_file_path(canonical_path, file_root) };

  // Validate source exists
  std::error_code ec;
  if (!std::filesystem::exists(named, ec)) {
    throw_runtime_error({ "fetch: source file does not exist: ", named });
  }
  if (ec) {
    throw_runtime_error({ "fetch: failed to check source: ", named, ": ", ec.message() });
  }

  bool const is_directory{ std::filesystem::is_directory(named, ec) };
  if (ec) {
    throw_runtime_error(
        { "fetch: failed to check if source is directory: ", named, ": ", ec.message() });
  }
  // A directory named through a link is the one it names; links inside it stay links.
  auto const source{ is_directory ? util_canonical_path(named) : named };
  if (is_directory && util_path_inside(util_canonical_path(destination), source)) {
    throw_runtime_error({ "fetch: destination ", destination, " is inside its source" });
  }

  auto const dest{ prepare_destination(destination) };

  if (is_directory) {
    // Links land as links. copy() replaces files but not links, so clear their places.
    for (std::filesystem::recursive_directory_iterator it{ source, ec }, end;
         !ec && it != end;
         it.increment(ec)) {
      if (std::error_code link_ec; it->is_symlink(link_ec)) {
        std::filesystem::remove(dest / it->path().lexically_relative(source), link_ec);
      }
    }
    std::filesystem::copy(source,
                          dest,
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::copy_symlinks |
                              std::filesystem::copy_options::overwrite_existing,
                          ec);
    if (ec) {
      throw_runtime_error({ "fetch: failed to copy directory: ",
                            source,
                            " -> ",
                            dest,
                            ": ",
                            ec.message() });
    }
  } else {
    std::filesystem::copy_file(source,
                               dest,
                               std::filesystem::copy_options::overwrite_existing,
                               ec);
    if (ec) {
      throw_runtime_error(
          { "fetch: failed to copy file: ", source, " -> ", dest, ": ", ec.message() });
    }
  }

  return fetch_result{ .scheme = uri_scheme::LOCAL_FILE_ABSOLUTE,
                       .resolved_source = source,
                       .resolved_destination = dest };
}

// As git clone: only a new or an empty destination, left as it was found on failure, so
// the caller's own files are safe and trying again is not refused.
void fetch_git_into(fetch_request_git const &req,
                    std::filesystem::path const &dest,
                    std::string const &trace_spec,
                    std::mutex &predicates) {
  std::error_code ec;
  bool const existed{ std::filesystem::exists(dest, ec) };
  if (ec || (existed && (!std::filesystem::is_directory(dest, ec) ||
                         !std::filesystem::is_empty(dest, ec) || ec))) {
    throw_runtime_error(
        { "fetch: git destination exists and is not an empty directory: ", dest });
  }

  try {
    fetch_git(req, dest, trace_spec, predicates);
  } catch (...) {
    if (!existed) {
      tree_remove_best_effort(dest);
    } else {
      std::vector<std::filesystem::directory_entry> const partial{
        std::filesystem::directory_iterator{ dest, ec },
        std::filesystem::directory_iterator{}
      };
      for (auto const &entry : partial) { tree_remove_best_effort(entry.path()); }
    }
    throw;
  }
}

fetch_result fetch_single(fetch_request const &request,
                          std::string const &trace_spec,
                          std::mutex &predicates) {
  // Every scheme resolves its source the same way, and an unresolvable one is a caller
  // bug, not a transport failure.
  auto const classify{ [](std::string const &source) {
    auto const info{ uri_classify(source) };
    if (info.canonical.empty() && info.scheme == uri_scheme::UNKNOWN) {
      throw std::invalid_argument("fetch: source URI is empty");
    }
    return info;
  } };

  // Each attempt re-runs the backend's own setup, including truncating the destination.
  auto const retrying{ [&](auto const &req, auto const &attempt) -> fetch_result {
    std::optional<fetch_result> result;
    fetch_retrying([&] { result = attempt(); }, req.progress, trace_spec, req.source);
    return std::move(*result);
  } };

  auto const download{ [&](auto const &req, std::optional<std::string> const &post_data) {
    return retrying(req, [&] {
      auto const info{ classify(req.source) };
      return fetch_result{
        .scheme = info.scheme,
        .resolved_source = std::filesystem::path{ info.canonical },
        .resolved_destination =
            fetch_http_download(info.canonical, req.destination, req.progress, post_data)
      };
    });
  } };

  return envy::visit(
      match{
          [&](fetch_request_http const &req) { return download(req, req.post_data); },
          [&](fetch_request_https const &req) { return download(req, req.post_data); },
          [&](fetch_request_ftp const &req) { return download(req, std::nullopt); },
          [&](fetch_request_ftps const &req) { return download(req, std::nullopt); },
          // aws-c-s3 retries 500/503/SlowDown itself; only 429/502/504 come back as
          // retryable fetch_errors for the shared policy.
          [&](fetch_request_s3 const &req) {
            return retrying(req, [&] {
              auto const info{ classify(req.source) };
              return fetch_result{ .scheme = info.scheme,
                                   .resolved_source =
                                       std::filesystem::path{ info.canonical },
                                   .resolved_destination = aws_s3_download(
                                       s3_download_request{ .uri = info.canonical,
                                                            .destination = req.destination,
                                                            .region = req.region,
                                                            .progress = req.progress }) };
            });
          },
          [&](fetch_request_file const &req) -> fetch_result {
            return fetch_local_file(classify(req.source).canonical,
                                    req.destination,
                                    req.file_root);
          },
          // Retried per repository inside: one blip must not restart a submodule tree.
          [&](fetch_request_git const &req) -> fetch_result {
            auto const dest{ prepare_destination(req.destination) };
            fetch_git_into(req, dest, trace_spec, predicates);
            return fetch_result{ .scheme = req.scheme,
                                 .resolved_source = std::filesystem::path{ req.source },
                                 .resolved_destination = dest };
          },
      },
      request);
}

struct retry_policy {
  int attempts;  // hard ceiling; the time budget is what normally binds
  std::chrono::milliseconds base_delay;
  // Elapsed from the first failure, not time asleep: an attempt that burns its own
  // 30-second connect timeout has spent the budget as surely as a wait would.
  std::chrono::milliseconds budget;
};

// A single wait longer than this buys nothing a shorter one plus another attempt does not.
constexpr std::chrono::milliseconds kMaxRetryDelay{ 30000 };

// A host that will not finish a handshake is down rather than busy, and rarely recovers
// inside a minute. Throttling and 5xx storms do, so only those earn the full budget.
constexpr std::chrono::milliseconds kConnectBudget{ 5000 };

int env_int(char const *name, int fallback, int lo, int hi) {
  char const *val{ std::getenv(name) };
  if (!val || !*val) { return fallback; }
  char *end{ nullptr };
  long const parsed{ std::strtol(val, &end, 10) };
  return (*end == '\0' && parsed >= lo && parsed <= hi) ? static_cast<int>(parsed)
                                                        : fallback;
}

// Read once: the knobs exist for CI and for tests that cannot afford real backoff,
// and re-reading the environment per attempt would only invite it to change mid-fetch.
retry_policy const &fetch_retry_policy() {
  static retry_policy const policy{
    .attempts = env_int("ENVY_FETCH_ATTEMPTS", 10, 1, 100),
    .base_delay =
        std::chrono::milliseconds{ env_int("ENVY_FETCH_RETRY_BASE_MS", 1000, 0, 60000) },
    .budget =
        std::chrono::milliseconds{ env_int("ENVY_FETCH_BUDGET_MS", 90000, 0, 3600000) }
  };
  return policy;
}

// A fetch_once_scope is open, and what each source it found down died of.
std::atomic_bool g_once{ false };
std::mutex g_once_mutex;
std::vector<std::pair<std::string, fetch_error>> g_once_failed;  // guarded by g_once_mutex

// fetch() runs a thread per request, so an unjittered wait marches a batch that all
// failed against one bad mirror straight back onto it in lockstep.
std::chrono::milliseconds jittered(std::chrono::milliseconds value, double lo, double hi) {
  static thread_local std::mt19937 rng{ std::random_device{}() };
  std::uniform_real_distribution<double> spread{ lo, hi };
  return std::chrono::milliseconds{ static_cast<std::chrono::milliseconds::rep>(
      static_cast<double>(value.count()) * spread(rng)) };
}

// Exponential (1x, 2x, 4x ... of base) over +/-50%. Doubling rather than quadrupling
// keeps several attempts inside the first few seconds, where transient faults live.
std::chrono::milliseconds retry_delay(int attempt, std::chrono::milliseconds base) {
  if (base.count() <= 0) { return std::chrono::milliseconds::zero(); }
  auto const scaled{ base.count() << std::min(attempt - 1, 20) };
  return std::min(kMaxRetryDelay, jittered(std::chrono::milliseconds{ scaled }, 0.5, 1.5));
}

// How long to wait before the next attempt, or nullopt for "stop trying": the budget is
// spent, or the server asked for longer than it has left, and coming back early against
// an explicit Retry-After would only earn the same answer.
std::optional<std::chrono::milliseconds> next_delay(int attempt,
                                                    std::chrono::milliseconds remaining,
                                                    fetch_error const &err,
                                                    retry_policy const &policy) {
  if (remaining <= std::chrono::milliseconds::zero()) { return std::nullopt; }

  auto const curve{ retry_delay(attempt, policy.base_delay) };
  auto const asked{ err.retry_after().value_or(std::chrono::seconds::zero()) };
  if (asked <= std::chrono::seconds::zero()) { return std::min(curve, remaining); }

  // Retry-After is a floor, not an override. It is the one wait every thread takes from
  // the same host at the same instant, so it is jittered upward -- never back below what
  // the server asked for -- rather than handed out verbatim to a whole batch.
  auto const floor{ std::chrono::duration_cast<std::chrono::milliseconds>(asked) };
  if (floor > remaining) { return std::nullopt; }
  return std::clamp(std::max(curve, jittered(floor, 1.0, 1.5)), floor, remaining);
}

// Sliced so the row can count the wait down, and so an abort does not have to sit
// through a 30-second nap. False means the caller asked to stop.
bool sleep_reporting(std::chrono::milliseconds delay,
                     fetch_progress_cb_t const &progress,
                     int attempt,
                     char const *reason) {
  constexpr std::chrono::milliseconds kTick{ 250 };
  auto const deadline{ std::chrono::steady_clock::now() + delay };

  for (auto now{ std::chrono::steady_clock::now() }; now < deadline;
       now = std::chrono::steady_clock::now()) {
    auto const remaining{ std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                                                now) };
    if (progress &&
        !progress(fetch_progress_t{ std::in_place_type<fetch_retry_progress>,
                                    fetch_retry_progress{ .attempt = attempt,
                                                          .remaining = remaining,
                                                          .reason = reason } })) {
      return false;
    }
    std::this_thread::sleep_for(std::min(kTick, remaining));
  }
  return true;
}

// Long enough to scan a big archive on a slow, busy runner. A holder still there after
// that is stuck, and the error names it.
std::chrono::milliseconds fetch_release_budget() {
  static std::chrono::milliseconds const budget{
    env_int("ENVY_FETCH_RELEASE_BUDGET_MS", 120000, 0, 3600000)
  };
  return budget;
}

std::string describe_holders(std::vector<platform::file_holder> const &holders) {
  std::string out;
  for (auto const &h : holders) {
    if (!out.empty()) { out += ", "; }
    out += h.name + " (pid " + std::to_string(h.pid) + ")";
  }
  return out;
}

void await_file_release(std::filesystem::path const &file,
                        function_ref<void(fetch_release_progress const &)> on_wait,
                        std::string const &trace_spec) {
  if (platform::file_released(file)) { return; }

  // Most holds end within a second, and Restart Manager queries are slow. The first
  // query runs after one second and later ones every five, so holder names stay current.
  constexpr std::chrono::milliseconds kMaxDelay{ 250 };
  constexpr std::chrono::seconds kFirstQuery{ 1 };
  constexpr std::chrono::seconds kRequery{ 5 };

  auto const start{ std::chrono::steady_clock::now() };
  auto const budget{ fetch_release_budget() };
  auto next_query{ start + kFirstQuery };
  std::string holders;
  tui::debug("fetch: %s held, awaiting release", file.filename().string().c_str());

  auto const trace{ [&](bool released) {
    auto const ms{ std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start) };
    ENVY_TRACE(fetch_release_wait,
               trace_spec,
               .path = file.string(),
               .duration_ms = ms.count(),
               .holders = holders,
               .released = released);
    return ms;
  } };

  for (std::chrono::milliseconds delay{ 25 };; delay = std::min(delay * 2, kMaxDelay)) {
    auto const now{ std::chrono::steady_clock::now() };
    auto const elapsed{ std::chrono::duration_cast<std::chrono::milliseconds>(now -
                                                                              start) };
    bool const out_of_time{ elapsed >= budget };

    if (out_of_time || now >= next_query) {
      auto const found{ platform::file_holders(file) };
      holders = describe_holders(found);
      next_query = now + kRequery;
      // A handle envy itself holds stays open for as long as this thread waits.
      auto const self{ static_cast<std::uint32_t>(platform::get_process_id()) };
      if (std::ranges::any_of(found, [&](auto const &h) { return h.pid == self; })) {
        trace(false);
        throw fetch_error(
            fetch_error_kind::LOCAL,
            file.string() + " is held open by this envy process (an unclosed io.open?)");
      }
    }

    if (out_of_time) {
      trace(false);
      char secs[32]{};
      std::snprintf(secs, sizeof(secs), "%.1f", elapsed.count() / 1000.0);
      throw fetch_error(fetch_error_kind::LOCAL,
                        file.string() + " still held" +
                            (holders.empty() ? "" : " by " + holders) + " after " + secs +
                            "s (ENVY_FETCH_RELEASE_BUDGET_MS)");
    }

    if (on_wait) {
      on_wait(
          fetch_release_progress{ .file = file, .elapsed = elapsed, .holders = holders });
    }
    std::this_thread::sleep_for(std::min(delay, budget - elapsed));

    if (platform::file_released(file)) {
      auto const waited{ trace(true) };
      tui::debug("fetch: %s released after %lldms",
                 file.filename().string().c_str(),
                 static_cast<long long>(waited.count()));
      return;
    }
  }
}

}  // namespace

void fetch_await_release(std::filesystem::path const &path,
                         function_ref<void(fetch_release_progress const &)> on_wait,
                         std::string const &trace_spec) {
  // For a directory (a fetch dir, a file:// copy, a committed tree), wait on each regular
  // file in it. Only Windows enforces share modes, so other platforms skip the walk.
  std::error_code ec;
  if (platform::native() != platform_id::WINDOWS ||
      !std::filesystem::is_directory(path, ec)) {
    await_file_release(path, on_wait, trace_spec);
    return;
  }
  for (std::filesystem::recursive_directory_iterator it{ path, ec }, end; !ec && it != end;
       it.increment(ec)) {
    if (std::error_code file_ec; it->is_regular_file(file_ec)) {
      await_file_release(it->path(), on_wait, trace_spec);
    }
  }
}

fetch_patience fetch_current_patience() {
  using std::chrono::seconds;
  return g_once ? fetch_patience{ .connect = seconds{ 5 }, .silence = seconds{ 10 } }
                : fetch_patience{ .connect = seconds{ 30 }, .silence = seconds{ 60 } };
}

fetch_once_scope::fetch_once_scope() {
  g_once = true;
  libgit2_set_timeouts();
}

fetch_once_scope::~fetch_once_scope() {
  g_once = false;
  libgit2_set_timeouts();
  g_once_failed.clear();
}

// The single retry seam. Retrying here rather than inside a backend gives http, ftp
// and git one policy; git calls in once per repository, so a tree of submodules never
// restarts whole. s3 joins only for the statuses aws-c-s3 won't retry itself. Safe
// because fetches are idempotent GETs and payloads are sha256-verified by the caller
// after transport, so a replay can never launder bad bytes.
void fetch_retrying(function_ref<void()> once,
                    fetch_progress_cb_t const &progress,
                    std::string const &trace_spec,
                    std::string const &url) {
  auto const &policy{ fetch_retry_policy() };

  // A server out of reach is down for every URL on it; an answer is that URL's alone.
  std::string const server{ url.substr(0, url.find('/', url.find("://") + 3)) };
  if (g_once) {
    std::lock_guard const lock(g_once_mutex);
    for (auto const &[source, error] : g_once_failed) {
      if (source == url || source == server) { throw fetch_error{ error }; }
    }
  }

  // Anchored on the first failure rather than on entry, so a long transfer that succeeds
  // late is never charged for a budget it did not need.
  std::optional<std::chrono::steady_clock::time_point> first_failure;

  for (int attempt{ 1 };; ++attempt) {
    try {
      return once();
    } catch (fetch_error const &e) {
      if (g_once && fetch_error_retryable(e)) {
        std::lock_guard const lock(g_once_mutex);
        bool const unreachable{ e.kind() == fetch_error_kind::CONNECT ||
                                e.kind() == fetch_error_kind::TIMEOUT };
        g_once_failed.emplace_back(unreachable ? server : url, e);
      }
      if (g_once || attempt >= policy.attempts || !fetch_error_retryable(e)) { throw; }

      auto const now{ std::chrono::steady_clock::now() };
      if (!first_failure) { first_failure = now; }

      // Read off the failure in hand, so a run that starts with a dead host and then
      // finds a throttling one earns the longer budget from that point.
      auto const budget{ e.kind() == fetch_error_kind::CONNECT
                             ? std::min(policy.budget, kConnectBudget)
                             : policy.budget };
      auto const remaining{ std::chrono::duration_cast<std::chrono::milliseconds>(
          *first_failure + budget - now) };

      auto const delay{ next_delay(attempt, remaining, e, policy) };
      if (!delay) { throw; }

      tui::debug("fetch: attempt %d failed (%s), retrying in %lldms: %s",
                 attempt,
                 fetch_error_kind_name(e.kind()),
                 static_cast<long long>(delay->count()),
                 e.what());
      ENVY_TRACE(download_retry,
                 trace_spec,
                 .url = url,
                 .attempt = attempt,
                 .delay_ms = static_cast<std::int64_t>(delay->count()),
                 .reason = fetch_error_kind_name(e.kind()),
                 .error = e.what());

      // A cancel during the wait is a cancel, not the transport failure that preceded it:
      // rethrowing `e` would report a retryable 503 where the caller asked to stop.
      if (!sleep_reporting(*delay, progress, attempt, fetch_error_kind_name(e.kind()))) {
        throw fetch_error(fetch_error_kind::ABORTED,
                          "fetch: aborted while waiting to retry " + url);
      }
    }
  }
}

std::vector<fetch_result_t> fetch(std::vector<fetch_request> const &requests,
                                  std::string trace_spec) {
  std::vector<fetch_result_t> results(requests.size());
  std::mutex predicates;

  parallel_for(requests.size(), kMaxTransfers, [&](size_t i) {
    // The source URL names the retry target, so it is always needed; the rest is
    // trace-only work gated on trace_enabled so a disabled stream costs nothing here.
    std::string const source{ envy::visit([](auto const &r) { return r.source; },
                                          requests[i]) };
    bool const tracing{ tui::trace_enabled() };
    if (tracing) {
      ENVY_TRACE(
          download_start,
          trace_spec,
          .url = source,
          .destination = envy::visit([](auto const &r) { return r.destination.string(); },
                                     requests[i]));
    }
    auto const start{ std::chrono::steady_clock::now() };

    try {
      results[i] = fetch_single(requests[i], trace_spec, predicates);

      if (tracing) {
        auto const &res{ std::get<fetch_result>(results[i]) };
        std::error_code size_ec;
        auto const bytes{
          std::filesystem::is_regular_file(res.resolved_destination, size_ec)
              ? std::filesystem::file_size(res.resolved_destination, size_ec)
              : 0
        };
        ENVY_TRACE(download_complete,
                   trace_spec,
                   .url = source,
                   .bytes = static_cast<std::int64_t>(size_ec ? 0 : bytes),
                   .duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - start)
                                      .count());
      }
    } catch (std::exception const &e) { results[i] = std::string(e.what()); } catch (...) {
      results[i] = "Unknown error during fetch";
    }

    if (tracing) {
      if (auto const *error{ std::get_if<std::string>(&results[i]) }) {
        ENVY_TRACE(download_failed, trace_spec, .url = source, .error = *error);
      }
    }
  });
  return results;
}

fetch_request fetch_request_from_url(std::string const &url,
                                     std::filesystem::path const &dest) {
  auto const info{ uri_classify(url) };
  switch (info.scheme) {
    case uri_scheme::HTTP: return fetch_request_http{ .source = url, .destination = dest };
    case uri_scheme::HTTPS:
      return fetch_request_https{ .source = url, .destination = dest };
    case uri_scheme::FTP: return fetch_request_ftp{ .source = url, .destination = dest };
    case uri_scheme::FTPS: return fetch_request_ftps{ .source = url, .destination = dest };
    case uri_scheme::S3: return fetch_request_s3{ .source = url, .destination = dest };
    case uri_scheme::LOCAL_FILE_ABSOLUTE:
    case uri_scheme::LOCAL_FILE_RELATIVE:
      return fetch_request_file{ .source = url, .destination = dest };
    default: throw std::runtime_error("Unsupported URL scheme: " + url);
  }
}

}  // namespace envy
