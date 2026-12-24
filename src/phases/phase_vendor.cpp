#include "phase_vendor.h"

#include "engine.h"
#include "pkg.h"
#include "platform.h"
#include "trace.h"
#include "tree_hash.h"
#include "tui.h"
#include "tui_actions.h"
#include "util.h"
#include "vendor.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace envy {

namespace {

namespace fs = std::filesystem;

// What the phase decided. `action` and `reason` go verbatim into the vendor_result
// trace, so a test can tell these apart without parsing prose.
enum class outcome { COPIED, REVENDORED, KEPT, CURRENT };

struct verdict {
  outcome kind;
  char const *action;
  char const *reason;
};

constexpr verdict kAbsent{ outcome::COPIED, "copied", "absent" };
constexpr verdict kMismatch{ outcome::REVENDORED, "redeployed", "mismatch" };
constexpr verdict kKept{ outcome::KEPT, "kept", "mismatch" };
constexpr verdict kCurrent{ outcome::CURRENT, "up_to_date", "current" };

void spin(pkg *p, std::string const &label, std::string text) {
  if (!p->tui_section) { return; }
  tui::section_set_content(
      p->tui_section,
      tui::section_frame{ .label = label,
                          .content = tui::spinner_data{
                              .text = std::move(text),
                              .start_time = std::chrono::steady_clock::now() } });
}

// A bar, not a spinner: tree_list already counted the work. `terminal` is the row's last
// word, and lands as soon as it is set.
void bar(pkg *p,
         std::string const &label,
         double percent,
         std::string status,
         bool terminal) {
  if (!p->tui_section) { return; }
  tui::section_set_content(
      p->tui_section,
      tui::section_frame{
          .label = label,
          .content = tui::progress_data{ .percent = percent, .status = std::move(status) },
          .terminal = terminal });
}

// macOS 15 renames no directory its owner can't write, as a read-only cache's payload is.
void rename_tree(fs::path const &from, fs::path const &to) {
  std::error_code ec;
  if (fs::symlink_status(from, ec).type() == fs::file_type::directory) {
    fs::permissions(from, fs::perms::owner_write, fs::perm_options::add, ec);
  }
  platform::atomic_rename(from, to);
}

}  // namespace

void run_vendor_phase(pkg *p, engine &eng) {
  phase_trace_scope const phase_scope{ p->cfg->identity,
                                       pkg_phase::pkg_vendor,
                                       std::chrono::steady_clock::now() };

  auto const *plan{ eng.vendor() };
  if (!plan) { return; }  // Not a vendoring run; short-circuit.

  auto const *destination{ plan->find(p->key) };
  if (!destination) { return; }  // This package was never asked for.

  // spec_fetch rejects user-managed, and a bundle entry cannot carry `vendor`, so this
  // only fires if a new package type appeared.
  if (p->type != pkg_type::CACHE_MANAGED) {
    throw_runtime_error(
        { "vendor: ", p->cfg->identity, " has no cached payload to vendor" });
  }

  auto const start{ std::chrono::steady_clock::now() };
  bool const dry{ plan->dry_run };  // decide as usual, write nothing

  // Stage accounting, reported on vendor_result. Hashing, wiping and copying answer to
  // different limits -- cores, the filesystem's unlink path, and copy bandwidth -- so
  // one duration cannot say which of them a slow run was waiting on.
  std::int64_t hash_ms{ 0 }, wipe_ms{ 0 }, copy_ms{ 0 };
  auto const elapsed_ms{ [](std::chrono::steady_clock::time_point since) {
    return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - since)
                                         .count());
  } };
  std::string const label{ "[" + p->cfg->identity + "]" };
  fs::path const &dest{ destination->dir };
  vendor_validate_destination(dest, plan->project_root, p->cfg->identity);
  // Every destination this phase says out loud is project-relative: it always sits under
  // the project root, and a row is one line. Errors below keep the absolute path, which
  // is what someone chasing a failed unlink or mkdir needs.
  std::string const shown{ dest.lexically_relative(plan->project_root).generic_string() };
  auto const &filter{ p->vendor_filter };

  // What the drift check found in the destination. The wipe below deletes exactly this,
  // rather than walking the same tree a second time to rediscover it.
  std::vector<tree_entry> present;

  auto const decide{ [&] {
    present.clear();
    std::error_code ec;
    auto const type{ fs::symlink_status(dest, ec).type() };
    if (type == fs::file_type::not_found) { return kAbsent; }
    if (type == fs::file_type::none) {
      throw_runtime_error({ "vendor: cannot stat ", dest, ": ", ec.message() });
    }

    // Hashed whole, with no selectors: whatever sits in the destination counts, which
    // is what makes a stray file a mismatch. The payload is hashed too, never a digest of
    // it kept from before: its own tools may write into pkg/, and a copy holds what is
    // there now. A file or a dangling link there has no tree to hash, and never matches.
    if (fs::is_directory(dest, ec) && tree_hash(dest, {}, 0, nullptr, &present).digest ==
                                          tree_hash(p->pkg_path, filter).digest) {
      return kCurrent;
    }
    return destination->auto_sync ? kMismatch : kKept;
  } };

  // Renames empty and fill the destination, so an interrupted copy never reads as the
  // project's own edit.
  fs::path const staged{ vendor_staging_path(dest) };

  // An install on another cache, or a read-only one, may be replacing it: what isn't in
  // place, or left something behind, is looked at again under the destination's own lock.
  fs::path const lock_path{ vendor_lock_path(dest) };
  std::optional<platform::file_lock> lock;
  auto const chosen{ [&] {
    auto hash_start{ std::chrono::steady_clock::now() };
    if (!dry) {
      try {
        auto const first{ decide() };
        std::error_code ec;
        if (first.kind != outcome::COPIED && first.kind != outcome::REVENDORED &&
            !fs::exists(staged, ec) && !fs::exists(lock_path, ec)) {
          hash_ms = elapsed_ms(hash_start);
          return first;
        }
      } catch (std::exception const &) {}  // moved while read, or the next one throws too
      fs::create_directories(dest.parent_path());
      lock.emplace(lock_path,
                   tui_actions::lock_wait_spinner(p->tui_section,
                                                  p->cfg->identity,
                                                  "vendor:" + shown));
      hash_start = std::chrono::steady_clock::now();
    }
    auto const settled{ decide() };
    hash_ms = elapsed_ms(hash_start);
    return settled;
  }() };
  auto const &[kind, action, reason]{ chosen };
  // Only a write counts: KEPT leaves the mismatch alone and a dry run touches nothing.
  p->vendor_wrote = !dry && (kind == outcome::COPIED || kind == outcome::REVENDORED);

  std::uint64_t files{ 0 }, bytes{ 0 };

  scoped_path_cleanup const unfinished{ lock ? staged : fs::path{} };

  if (kind == outcome::KEPT) {
    // Exempted by `auto_sync = false`: say so and leave it. A warning, not a log line --
    // the project asked to own this directory, and it is now out of step with the
    // package it came from.
    tui::warn(
        "vendored copy at %s no longer matches the package; left as it is "
        "(vendor.auto_sync = false; 'envy vendor --force' restores it)",
        shown.c_str());
    p->vendor_outcome = "kept " + shown + ": contents differ from the package";
  } else if (kind != outcome::CURRENT) {
    if (!dry) { spin(p, label, "vendoring..."); }
    auto const copy_start{ std::chrono::steady_clock::now() };
    auto const entries{ tree_list(p->pkg_path, filter) };

    auto const clear_staged{ [&] {
      if (auto const ec{ tree_remove_insisting(staged) }) {
        throw_runtime_error({ "vendor: cannot clear ", staged, ": ", ec.message() });
      }
    } };

    // Wipe rather than merge: a file the payload dropped must not survive, and
    // reconciling two trees is the same walk plus a way to get it wrong.
    if (!dry) {
      auto const wipe_start{ std::chrono::steady_clock::now() };
      thread_budget const budget{ plan->threads };
      clear_staged();
      if (kind == outcome::REVENDORED) {
        rename_tree(dest, staged);
        // The listed delete is the fast path, clear_staged the backstop -- and alone for a
        // symlink, whose listing names files of a target the package does not own.
        std::error_code link_ec;
        if (present.empty() || fs::is_symlink(staged, link_ec) ||
            !tree_remove_listed(staged, present, budget.threads())) {
          clear_staged();
        }
      }
      wipe_ms = elapsed_ms(wipe_start);
    }

    // Count files, not entries: directories are free to make, symlinks cost nothing to
    // write, and the file count is both the row's denominator and its last word.
    auto const total{ std::ranges::count_if(entries, [](tree_entry const &e) {
      return e.kind == tree_entry_kind::FILE;
    }) };
    for (auto const &e : entries) {
      if (e.kind != tree_entry_kind::FILE) { continue; }
      ++files;
      bytes += e.size;
    }

    if (!dry) {
      thread_budget const budget{ plan->threads };
      tree_copy(p->pkg_path,
                staged,
                entries,
                "vendor",
                budget.threads(),
                [&](std::uint64_t done) {
                  bar(p,
                      label,
                      100.0 * static_cast<double>(done) /
                          static_cast<double>(std::max<std::int64_t>(total, 1)),
                      std::to_string(done) + "/" + std::to_string(total) + " files",
                      false);
                });
      rename_tree(staged, dest);
    }

    // The last word names the cause: a wipe-and-recopy over someone's edited tree is
    // worth more than a file count. The destination goes before it rather than after --
    // "N files: contents were dirty to <dir>" reads as if the directory were the dirt.
    bool const revendor{ kind == outcome::REVENDORED };
    std::string const counted{ (revendor ? (dry ? "would re-vendor " : "re-vendored ")
                                         : (dry ? "would vendor " : "vendored ")) +
                               std::to_string(files) + " files" };
    char const *const cause{ revendor ? ": contents were dirty" : "" };
    copy_ms = elapsed_ms(copy_start) - wipe_ms;  // the walk and the writes, not the wipe
    p->vendor_outcome = counted + " to " + shown + cause;
    if (!dry) { bar(p, label, 100.0, counted + cause, true); }
    tui::debug("%s", p->vendor_outcome.c_str());
  } else {
    p->vendor_outcome = "up to date: " + shown;
    tui::debug("vendor copy at %s is up to date", shown.c_str());
  }

  auto const duration_ms{ std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count() };

  ENVY_TRACE(vendor_result,
             p->cfg->identity,
             .path = dest.generic_string(),
             .action = action,
             .reason = reason,
             .dry_run = dry,
             .files = static_cast<std::int64_t>(files),
             .bytes = static_cast<std::int64_t>(bytes),
             .hash_ms = hash_ms,
             .wipe_ms = wipe_ms,
             .copy_ms = copy_ms,
             .duration_ms = static_cast<std::int64_t>(duration_ms));
}

}  // namespace envy
