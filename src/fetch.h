#pragma once

#include "glob.h"
#include "uri.h"
#include "util.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace envy {

struct fetch_transfer_progress {
  std::uint64_t transferred{ 0 };
  std::optional<std::uint64_t> total;
};

struct fetch_git_progress {
  std::uint32_t total_objects{ 0 };
  std::uint32_t indexed_objects{ 0 };
  std::uint32_t received_objects{ 0 };
  std::uint32_t total_deltas{ 0 };
  std::uint32_t indexed_deltas{ 0 };
  std::uint64_t received_bytes{ 0 };
  // Writing the working tree, after the pack: seconds of silence on a large repository.
  std::uint64_t checkout_done{ 0 };
  std::uint64_t checkout_total{ 0 };  // 0 until checkout has counted its files
};

// A wait with nothing moving. Without a report of its own a backoff reads as a stall:
// the row would hold its last byte count for as long as the whole budget.
struct fetch_retry_progress {
  int attempt{ 0 };  // the attempt that just failed, not the one being waited for
  std::chrono::milliseconds remaining{ 0 };
  char const *reason{ "" };  // fetch_error_kind_name of the failure; always a literal
};

// One repository of a submodule tree still fetching, by '/'-joined path from the root.
struct fetch_git_repo_progress {
  std::string path;
  fetch_git_progress counters;
  std::optional<fetch_retry_progress> retry;  // set while it waits out a backoff
};

// A git fetch once its first submodule is registered: repositories done of those found
// (the root excluded; `total` grows as fetched ones turn up their own), the whole tree's
// bytes, and every repository still in flight.
struct fetch_git_tree_progress {
  std::uint32_t done{ 0 };
  std::uint32_t total{ 0 };
  std::uint64_t received_bytes{ 0 };
  std::vector<fetch_git_repo_progress> in_flight;
};

using fetch_progress_t = std::variant<fetch_transfer_progress,
                                      fetch_git_progress,
                                      fetch_git_tree_progress,
                                      fetch_retry_progress>;
using fetch_progress_cb_t = std::function<bool(fetch_progress_t const &)>;

// A fetched file that another process (an antivirus scan, an indexer) holds open.
struct fetch_release_progress {
  std::filesystem::path file;
  std::chrono::milliseconds elapsed{ 0 };
  std::string holders;  // "name.exe (pid N), ...", empty until known
};

struct http_tag {};
struct https_tag {};

template <typename SchemeTag>
struct http_request {
  std::string source;
  std::filesystem::path destination;
  fetch_progress_cb_t progress{};
  std::optional<std::string> post_data;
};

using fetch_request_http = http_request<http_tag>;
using fetch_request_https = http_request<https_tag>;

struct ftp_tag {};
struct ftps_tag {};

template <typename SchemeTag>
struct ftp_request {
  std::string source;
  std::filesystem::path destination;
  fetch_progress_cb_t progress{};
};

using fetch_request_ftp = ftp_request<ftp_tag>;
using fetch_request_ftps = ftp_request<ftps_tag>;

// S3 fetch request with region
struct fetch_request_s3 {
  std::string source;
  std::filesystem::path destination;
  fetch_progress_cb_t progress{};
  std::string region;
};

// Local file fetch request with file_root
struct fetch_request_file {
  std::string source;
  std::filesystem::path destination;
  fetch_progress_cb_t progress{};
  std::filesystem::path file_root;
};

// A submodule as its parent records it: what a `submodules` predicate is asked about.
struct git_submodule_info {
  std::string_view name;  // its .gitmodules stanza
  std::string_view path;  // '/'-joined from the root
  std::string_view url;   // resolved against the parent's
  std::string_view sha;   // the commit the parent records
};

// True fetches the submodule and asks again of each of its own; false prunes the subtree.
using git_submodule_pred = std::function<bool(git_submodule_info const &)>;

// Path selectors (empty takes all) or a predicate.
using git_submodule_select = std::variant<glob_filter, git_submodule_pred>;

// Git fetch request: `ref` is a full commit sha or an advertised branch/tag name.
struct fetch_request_git {
  std::string source;
  std::filesystem::path destination;
  fetch_progress_cb_t progress{};
  std::string ref;
  uri_scheme scheme{ uri_scheme::GIT };            // GIT or GIT_HTTPS
  std::optional<git_submodule_select> submodules;  // none when unset
};

using fetch_request = std::variant<fetch_request_http,
                                   fetch_request_https,
                                   fetch_request_ftp,
                                   fetch_request_ftps,
                                   fetch_request_s3,
                                   fetch_request_file,
                                   fetch_request_git>;

struct fetch_result {
  uri_scheme scheme;
  std::filesystem::path resolved_source;
  std::filesystem::path resolved_destination;
};

using fetch_result_t = std::variant<fetch_result, std::string>;  // string on error

// trace_spec labels emitted download_* trace events with the requesting package
// identity (empty = engine/command-scoped). A call's submodule predicates run one at a
// time, whatever thread asks: they may share a Lua state.
std::vector<fetch_result_t> fetch(std::vector<fetch_request> const &requests,
                                  std::string trace_spec = {});

// How long a server may take to connect, and then to go on saying nothing.
struct fetch_patience {
  std::chrono::seconds connect;
  std::chrono::seconds silence;
};
fetch_patience fetch_current_patience();

// While one lives, fetches are for what the command can do without: each source is asked
// once, and briefly. Process-wide, so open it only while nothing else fetches.
class fetch_once_scope : unmovable {
 public:
  fetch_once_scope();
  ~fetch_once_scope();
};

// Run `once` under the transport retry policy every scheme shares, reporting backoff
// waits through `progress`; rethrows the last fetch_error once retrying stops paying.
void fetch_retrying(function_ref<void()> once,
                    fetch_progress_cb_t const &progress,
                    std::string const &trace_spec,
                    std::string const &url);

// Waits until `path` is released (platform::file_released), or each regular file under it
// when it is a directory, calling `on_wait` while a file is held. Throws fetch_error after
// ENVY_FETCH_RELEASE_BUDGET_MS (default 2 min, 0 fails at the first held probe), or at
// once when the holder is this process. A released file costs one probe. STAGE and
// INSTALL call it on the fetch dir. envy.commit_fetch calls it on each file it moves.
void fetch_await_release(std::filesystem::path const &path,
                         function_ref<void(fetch_release_progress const &)> on_wait,
                         std::string const &trace_spec);

// Build a fetch_request from a URL + destination. Handles HTTP, HTTPS, FTP, FTPS, S3,
// and local files. Throws on git, SSH, or unknown schemes.
fetch_request fetch_request_from_url(std::string const &url,
                                     std::filesystem::path const &dest);

}  // namespace envy
