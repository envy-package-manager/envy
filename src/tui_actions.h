#pragma once

#include "extract.h"
#include "fetch.h"
#include "platform.h"
#include "sha256.h"
#include "shell.h"
#include "tui.h"
#include "util.h"

#include <chrono>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace envy::tui_actions {

// Shell command execution progress tracker
// Lifetime: matches shell_run() blocking call
class run_progress {
 public:
  run_progress(tui::section_handle section,
               std::string const &pkg_identity,
               std::filesystem::path const &cache_root,
               product_map_t products = {});

  void on_command_start(std::string_view cmd);
  void on_output_line(std::string_view line);

 private:
  tui::section_handle section_;
  std::string label_;
  std::filesystem::path cache_root_;
  product_map_t products_;
  std::chrono::steady_clock::time_point start_time_;
  std::vector<std::string> lines_;  // the last kShownLines: each line publishes a copy
  std::string header_text_;
};

// An archive row. Stated totals: "3/12 files 1.00KB/4.00KB" over a bar on bytes (files
// when there are none). Otherwise "3 files" over a bar on the archive bytes read.
tui::section_frame archive_progress_frame(std::string const &label,
                                          extract_progress const &prog,
                                          std::string_view suffix,
                                          bool terminal);

// The row for extracting one archive, or a set of items with a child row each. totals:
// the set's contents, when every item states its own; input_total: their bytes on disk.
class extract_progress_tracker {
 public:
  extract_progress_tracker(tui::section_handle section,
                           std::string const &pkg_identity,
                           std::vector<std::string> items,
                           std::uint64_t input_total,
                           std::optional<extract_totals> totals);

  bool operator()(extract_progress const &item);  // the item in flight
  void begin(std::size_t idx);                    // a set's item idx starts
  void end(std::uint64_t item_size);              // the item in flight is fully read

  // Land the row on a full bar: the last callback fires before the archive is closed out,
  // so the row would otherwise keep whatever partial frame it ended on.
  void finish();

  tui::section_frame frame(bool terminal) const;

 private:
  void publish(bool terminal) const;

  tui::section_handle section_;
  std::string label_;
  std::vector<tui::section_frame> children_;  // empty for a lone item
  std::string suffix_;                        // a lone item's name
  std::optional<std::size_t> current_;
  extract_progress done_;  // finished items, plus the set's input total and totals
  extract_progress item_;  // the item in flight
};

// extract() under an extract_progress_tracker row; kInvalidSection extracts silently.
std::uint64_t extract_tracked(std::filesystem::path const &archive_path,
                              std::filesystem::path const &destination,
                              extract_options options,
                              tui::section_handle section,
                              std::string const &pkg_identity,
                              std::string const &name);

// A git fetch's row once its submodules have started: X/Y submodules over the whole
// tree's bytes, one child row per repository in flight. `suffix` trails the status, as a
// lone row's item label does.
tui::section_frame fetch_git_tree_frame(std::string const &label,
                                        fetch_git_tree_progress const &prog,
                                        std::string_view suffix);

// The one transfer progress tracker: every download in the process reports through
// it, HTTP or git, one file or many. A single label renders as one row labeled with
// the package identity; several render as a parent row (group_text, e.g. "fetch",
// "upload") over indented per-file children.
// Lifetime: matches the blocking call for multiple transfers
class fetch_all_progress_tracker {
 public:
  fetch_all_progress_tracker(tui::section_handle section,
                             std::string const &pkg_identity,
                             std::vector<std::string> const &labels,
                             std::string group_text);

  fetch_progress_cb_t make_callback(std::size_t slot);

  // Land every row on its terminal frame: callbacks stop firing before teardown, so the
  // last frame the renderer sees is otherwise mid-flight. `results` is by slot and empty
  // means all ok; a failed slot keeps its last frame.
  void finish(std::vector<fetch_result_t> const &results = {});

 private:
  // A clone reports two phases through one callback: objects arriving, then deltas
  // resolving. Each percent is monotonic within its own phase — a shared clamp would
  // pin delta resolution at the receive phase's 100%.
  struct git_state {
    double last_receive_percent{ 0.0 };
    double last_delta_percent{ 0.0 };
    std::uint32_t max_total_objects{ 0 };
    std::uint32_t last_received_objects{ 0 };
    std::uint32_t max_total_deltas{ 0 };
    std::uint32_t last_indexed_deltas{ 0 };
    std::uint64_t last_bytes{ 0 };
  };

  // What a completed slot reports: git rows count objects, HTTP rows bytes. `bytes` is the
  // advertised length once one has been seen, otherwise the last count transferred.
  struct slot_total {
    std::uint64_t bytes{ 0 };
    bool bytes_known{ false };
    bool is_git{ false };
    std::uint32_t submodules{ 0 };  // a git tree's, once any were found
  };

  void update_transfer(std::size_t slot, fetch_transfer_progress const &prog);
  void update_git(std::size_t slot, fetch_git_progress const &prog);
  void update_tree(std::size_t slot, fetch_git_tree_progress const &prog);
  void update_retry(std::size_t slot, fetch_retry_progress const &prog);
  void set_frame(std::size_t slot, tui::section_frame child_frame);
  void publish_unlocked(bool terminal);  // push children_ out; caller holds mutex_
  tui::section_frame final_frame_unlocked(std::size_t slot) const;

  tui::section_handle section_;
  std::string label_;
  std::string group_text_;
  std::chrono::steady_clock::time_point start_time_;
  std::vector<std::string> const labels_;  // read unlocked: S3 reports from many threads
  std::mutex mutex_;
  std::vector<tui::section_frame> children_;
  std::vector<git_state> git_states_;
  std::vector<slot_total> slot_totals_;
  bool grouped_;
};

// Formats a release wait, e.g. "awaiting release 3s from MsMpEng.exe (pid 4321)".
std::string release_text(fetch_release_progress const &prog);

// Calls fetch_await_release and shows the wait as a spinner on `section`, followed by
// the held file's name.
void await_release_tracked(std::filesystem::path const &path,
                           tui::section_handle section,
                           std::string const &identity);

// A row for a wait with nothing to count: another envy owns the entry for as long as its
// own work takes. Pass to cache::ensure_* as `on_lock_contended`; it names what is waited
// for.
platform::file_lock::contended_cb_t lock_wait_spinner(tui::section_handle section,
                                                      std::string const &row_label,
                                                      std::string what);

// A bar for anything counting bytes toward a known total (sha256, archive writers). `verb`
// leads the status ("hashing 210.00MB/499.97MB pkg.tar.zst"); terminal once done == total.
byte_progress_cb_t byte_progress_bar(tui::section_handle section,
                                     std::string const &row_label,
                                     std::string verb,
                                     std::string item);

// Hash a file with a bar on `section`: sha256() + byte_progress_bar(), for the many
// callers that hash one file and want the wait visible. `item` names the row, as in
// fetch_tracked -- pass the URL when the file is a temp whose name would say nothing.
sha256_t sha256_tracked(std::filesystem::path const &file,
                        tui::section_handle section,
                        std::string const &row_label,
                        std::string verb = "hashing",
                        std::optional<std::string> item = std::nullopt);

// Download with a progress bar on a scratch section, for command-level and bootstrap
// fetches that have no package row to draw on. Anything downloaded gets a bar; on success
// its row stays at a full bar, on failure it goes and the returned error is the report.
// `item_labels` names each transfer and must match `requests` in size — pass the URL when
// the destination is a temp file whose name would say nothing.
std::vector<fetch_result_t> fetch_tracked(std::vector<fetch_request> requests,
                                          std::string const &row_label,
                                          std::vector<std::string> const &item_labels,
                                          std::string trace_spec = {});

// One download on a row the caller owns (a package's), labeled by `url`'s filename.
// Success lands the bar at 100%; a failure keeps its last frame, and its error returns.
fetch_result_t fetch_on_row(fetch_request req,
                            tui::section_handle section,
                            std::string const &identity,
                            std::string const &url);

// "installed (1.2s)": an outcome that moved bytes shows its wall-clock.
std::string timed_outcome(std::string_view text,
                          std::chrono::steady_clock::duration elapsed);

// A package's last word: `text` as its row's final frame, or no row unless `keep_row`.
// Off a TTY it is also a log line led by `display` when set: INFO, or DEBUG if !`loud`.
void report_outcome(tui::section_handle section,
                    std::string const &identity,
                    std::string const &text,
                    bool keep_row,
                    std::string const &display = {},
                    bool loud = true);

// Unified shell execution with TUI progress tracking.
// Creates a run_progress tracker, shows scrubbed command header; the tracker itself
// controls how much output is displayed (e.g., limiting the visible output to 3 lines).
// Callers set up on_stdout_line/on_stderr_line for capture; this function overwrites
// on_output_line in cfg to route output through the progress tracker.
// If section is invalid, runs without progress tracking.
shell_result run_shell_with_progress(std::string_view script,
                                     tui::section_handle section,
                                     std::string const &pkg_identity,
                                     std::filesystem::path const &cache_root,
                                     shell_run_cfg cfg);

// What a failed command is reported as, a string verb or envy.run: "<what> (exit code N)",
// the command, then each stream that said anything, long ones cut in the middle.
std::string shell_failure_report(std::string_view what,
                                 std::string_view command,
                                 shell_result const &result,
                                 std::string_view stdout_text,
                                 std::string_view stderr_text);

// Run a phase's shell script. On nonzero exit, throws a shell_failure_report led by
// "<phase_label> shell script failed for <identity>".
void run_phase_shell_script(std::string_view script,
                            std::string_view phase_label,
                            std::filesystem::path const &cwd,
                            std::string const &identity,
                            resolved_shell shell,
                            tui::section_handle section,
                            std::filesystem::path const &cache_root,
                            shell_env_t env,
                            shell_terminal terminal);

}  // namespace envy::tui_actions
