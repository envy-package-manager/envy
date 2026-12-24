#include "phase_import.h"

#include "cache.h"
#include "engine.h"
#include "extract.h"
#include "fetch.h"
#include "package_depot.h"
#include "phase_check.h"
#include "pkg.h"
#include "pkg_cfg.h"
#include "platform.h"
#include "sha256.h"
#include "trace.h"
#include "tree_hash.h"
#include "tui.h"
#include "tui_actions.h"
#include "util.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace envy {

namespace {

bool directory_has_entries(std::filesystem::path const &dir) {
  std::error_code ec;
  std::filesystem::directory_iterator it{ dir, ec };
  return !ec && it != std::filesystem::directory_iterator{};
}

}  // namespace

depot_import depot_import_archive(std::filesystem::path const &archive,
                                  cache::scoped_entry_lock &lock,
                                  tui::section_handle section,
                                  std::string const &identity,
                                  std::string const &name) {
  namespace fs = std::filesystem;

  // Extracted aside, so an archive that fails partway leaves nothing a later phase could
  // mistake for its own: the install phase once marked a truncated pkg/ complete.
  fs::path const staging{ lock.work_dir() / "import" };
  scoped_path_cleanup const cleanup{ staging };
  tui::log_ctx_scope const log_ctx{ identity };  // `envy import <archive>` sets none

  try {
    std::optional<std::int64_t> date;
    tui_actions::extract_tracked(archive,
                                 staging,
                                 { .newest = &date },
                                 section,
                                 identity,
                                 name);
    lock.source_date() = date;

    // Renamed whole, so pkg/ or fetch/ holds all of the archive's tree or none of it. An
    // earlier import's word goes first: a clear that a held file stops leaves half of it.
    auto const take{ [&](fs::path const &from, fs::path const &to) {
      lock.use_fetch_import();
      if (auto const ec{ tree_remove_insisting(to) }) {
        throw fs::filesystem_error("import: cannot clear", to, ec);
      }
      fs::rename(from, to);
    } };
    if (directory_has_entries(staging / "pkg")) {
      take(staging / "pkg", lock.install_dir());
      return depot_import::PKG;
    }
    if (fs::is_directory(staging / "fetch")) {  // empty when FETCH supplies nothing
      fs::remove(staging / "fetch" /
                 "envy-complete");  // an older envy's; verbs see fetch/
      take(staging / "fetch", lock.fetch_dir());
      lock.mark_fetch_imported();
      return depot_import::FETCH;
    }
    return depot_import::NOTHING;
  } catch (...) {
    // A rename that failed may have cleared its target first; the phases that run
    // instead of the import write into both.
    std::error_code ec;
    fs::create_directories(lock.install_dir(), ec);
    fs::create_directories(lock.fetch_dir(), ec);
    throw;
  }
}

void run_import_phase(pkg *p, engine &eng) {
  phase_trace_scope const phase_scope{ p->cfg->identity,
                                       pkg_phase::pkg_import,
                                       std::chrono::steady_clock::now() };

  if (!p->lock) { return; }            // Cache hit or user-managed (never locks) — no work
  if (p->lock->is_fetch_imported()) {  // `envy import <archive>` already did it
    return check_again_to_build(p, eng);
  }

  auto const *depot{ p->depot };
  if (!depot || depot->empty()) { return; }  // No depot configured / exempt

  auto const [platform, arch]{ [&] {
    auto const lua_acc{ p->lua.lock() };
    sol::state_view lua{ *lua_acc };
    return std::pair{ lua["envy"]["PLATFORM"].get<std::string>(),
                      lua["envy"]["ARCH"].get<std::string>() };
  }() };
  std::string const hash_prefix{ p->canonical_identity_hash.substr(0, 16) };

  auto const location{ depot->find(p->cfg->identity, platform, arch, hash_prefix) };
  if (!location) {
    ENVY_TRACE(depot_check, p->cfg->identity, .sha = hash_prefix, .result = "miss");
    return;  // Depot miss — fall through to fetch
  }
  ENVY_TRACE(depot_check, p->cfg->identity, .sha = hash_prefix, .result = "hit");

  namespace fs = std::filesystem;

  tui::debug("import: depot hit — importing %s", location->url.c_str());

  // Every failure below but a refused symlink falls through to the fetch phase, which
  // builds from source.
  auto const imported{ [&]() -> std::optional<depot_import> {
    scoped_path_cleanup download{ fs::path{} };  // gone once imported, or not
    try {
      fs::path archive_path;

      // Local file: use directly; remote URL: download to temp dir
      if (fs::path const local_path{ location->url }; fs::exists(local_path)) {
        archive_path = fs::absolute(local_path);
      } else {
        fs::path const depot_fetch_dir{ p->lock->tmp_dir() / "depot-fetch" };
        fs::create_directory(depot_fetch_dir);
        download.reset(depot_fetch_dir);
        archive_path = depot_fetch_dir / "depot-archive.tar.zst";

        std::vector<fetch_request> requests;
        requests.push_back(fetch_request_from_url(location->url, archive_path));

        // Label with the source URL, not the destination: every depot archive lands on
        // the same fixed temp name, so a filename would label every package's row
        // identically.
        tui_actions::fetch_all_progress_tracker tracker{ p->tui_section,
                                                         p->cfg->identity,
                                                         { location->url },
                                                         "fetch" };
        envy::visit([&](auto &r) { r.progress = tracker.make_callback(0); }, requests[0]);

        auto const results{ fetch(requests, p->cfg->identity) };
        if (results.empty() || !std::holds_alternative<fetch_result>(results[0])) {
          auto const *error{ results.empty() ? nullptr
                                             : std::get_if<std::string>(&results[0]) };
          tui::warn("depot: failed to download archive %s: %s",
                    location->url.c_str(),
                    error ? error->c_str() : "unknown error");
          return std::nullopt;
        }
        tracker.finish();
      }

      // SHA256 verification when present (text manifests always supply it;
      // only build_from_directory omits it).
      if (location->sha256) {
        // The URL, not the path: every depot archive lands on the same fixed temp
        // filename, so the row would read "depot-archive.tar.zst" for every package.
        auto const actual{ tui_actions::sha256_tracked(archive_path,
                                                       p->tui_section,
                                                       p->cfg->identity,
                                                       "verifying",
                                                       location->url) };
        auto const actual_hex{ util_bytes_to_hex(actual.data(), actual.size()) };
        if (actual_hex != *location->sha256) {
          ENVY_TRACE(depot_check,
                     p->cfg->identity,
                     .sha = hash_prefix,
                     .result = "sha_mismatch");
          tui::warn("depot: SHA256 mismatch for %s (expected %s, got %s)",
                    location->url.c_str(),
                    location->sha256->c_str(),
                    actual_hex.c_str());
          return std::nullopt;
        }
      }

      // No suffix: every remote depot archive lands on the same fixed temp name.
      return depot_import_archive(archive_path,
                                  *p->lock,
                                  p->tui_section,
                                  p->cfg->identity,
                                  {});
    } catch (platform::symlink_unavailable const &) {
      throw;  // a source build makes the same links: no fallback does better
    } catch (std::exception const &e) {
      ENVY_TRACE(depot_check,
                 p->cfg->identity,
                 .sha = hash_prefix,
                 .result = "import_failed");
      tui::warn("depot: failed to import archive %s: %s", location->url.c_str(), e.what());
      return std::nullopt;
    }
  }() };
  if (!imported) { return check_again_to_build(p, eng); }

  std::string const label{ "[" + p->cfg->identity + "]" };
  switch (*imported) {
    case depot_import::PKG:
      p->lock->mark_install_complete();
      p->pkg_path = p->lock->install_dir();
      p->imported = true;  // completion reads this before the lock is gone
      p->lock.reset();
      tui::section_set_content(
          p->tui_section,
          tui::section_frame{ .label = label,
                              .content = tui::static_text_data{ .text = "imported" } });
      tui::debug("import: depot import complete at %s", p->pkg_path.string().c_str());
      return;
    case depot_import::FETCH:
      tui::section_set_content(p->tui_section,
                               tui::section_frame{ .label = label,
                                                   .content = tui::static_text_data{
                                                       .text = "imported (fetch)" } });
      tui::debug("import: depot fetch-only import — build phases continue");
      return check_again_to_build(p, eng);
    case depot_import::NOTHING:
      tui::warn("depot: archive %s did not populate pkg/ or fetch/ directories",
                location->url.c_str());
      return check_again_to_build(p, eng);
  }
}

}  // namespace envy
