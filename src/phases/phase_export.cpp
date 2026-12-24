#include "phase_export.h"

#include "cache.h"
#include "engine.h"
#include "extract.h"
#include "pkg.h"
#include "platform.h"
#include "sha256.h"
#include "trace.h"
#include "tui.h"
#include "tui_actions.h"
#include "util.h"

#include <chrono>
#include <filesystem>

namespace envy {
namespace {

// Without running FETCH: only a git source takes a `ref`.
bool declares_git_source(sol::object const &fetch) {
  auto const has_ref{ [](sol::object const &entry) {
    return entry.get_type() == sol::type::table &&
           sol::object{ entry.as<sol::table>()["ref"] }.valid();
  } };
  if (has_ref(fetch)) { return true; }
  if (fetch.get_type() != sol::type::table) { return false; }
  for (auto const &[_, entry] : fetch.as<sol::table>()) {
    if (has_ref(entry)) { return true; }
  }
  return false;
}

}  // namespace

void run_export_phase(pkg *p, engine &eng) {
  phase_trace_scope const phase_scope{ p->cfg->identity,
                                       pkg_phase::pkg_export,
                                       std::chrono::steady_clock::now() };

  auto const *ecfg{ eng.export_config() };
  if (!ecfg) { return; }  // Not an export run; short-circuit.

  if (p->type != pkg_type::CACHE_MANAGED) {
    if (ecfg->explicitly_requested) {
      eng.record_export_result(
          p->key,
          "skipped non-cache-managed package " + std::string(p->key.identity()));
    }
    return;
  }

  if (!ecfg->export_targets.contains(p->key)) { return; }  // Not a target.

  auto const [exportable, clones]{ [&] {
    auto const lua_acc{ p->lua.lock() };
    sol::state_view const lua{ *lua_acc };
    sol::object obj{ lua["EXPORTABLE"] };
    return std::pair{ obj.valid() && obj.get_type() == sol::type::boolean &&
                          obj.as<bool>(),
                      declares_git_source(lua["FETCH"]) };
  }() };

  std::string const prefix{ exportable ? "pkg" : "fetch" };
  std::filesystem::path const entry_dir{ p->pkg_path.parent_path() };
  std::filesystem::path const source_dir{ entry_dir / prefix };

  if (!exportable && (clones || !std::filesystem::is_directory(source_dir))) {
    throw_runtime_error(
        { "export: ",
          p->key.identity(),
          clones ? " fetches a git repository, and a fetch-only archive cannot carry the "
                   "clone"
                 : ": its install kept no fetch/ to archive, as when a verb moves or "
                   "changes what FETCH supplied, FETCH leaves it elsewhere, or the spec "
                   "was EXPORTABLE then",
          "; set EXPORTABLE = true to export the built package" });
  }

  if (exportable) {
    std::error_code ec;
    std::filesystem::directory_iterator it{ source_dir, ec };
    if (ec || it == std::filesystem::directory_iterator{}) {
      throw_runtime_error({ "export: ",
                            prefix,
                            "/ directory is empty or missing for ",
                            p->key.identity(),
                            " (package may predate export support)" });
    }
  }

  // The entry's own two dir names, so a DISPLAY label rides along for import to restore.
  std::string const filename{ entry_dir.parent_path().filename().string() + "-" +
                              entry_dir.filename().string() + ".tar.zst" };
  std::filesystem::path const output_path{ ecfg->output_dir / filename };

  // Written aside, then renamed: the output directory may be a depot being served, and a
  // failed or killed export must not cost it the archive already there.
  scoped_path_cleanup partial{ util_temp_sibling(output_path) };

  std::string const label{ "[" + std::string(p->key.identity()) + "]" };

  if (p->tui_section) {
    tui::section_set_content(
        p->tui_section,
        tui::section_frame{ .label = label,
                            .content = tui::spinner_data{
                                .text = "scanning...",
                                .start_time = std::chrono::steady_clock::now() } });
  }

  // The archive walks its source first, so every call carries the totals.
  extract_progress last;
  archive_create_tar_zst(
      partial.path(),
      source_dir,
      prefix,
      [&](extract_progress const &ep) {
        last = ep;
        if (p->tui_section) {
          tui::section_set_content(
              p->tui_section,
              tui_actions::archive_progress_frame(label, ep, {}, false));
        }
        return true;
      },
      cache::entry_source_date(entry_dir));
  if (p->tui_section) {  // land the bar, as hashing does, so a finished row is not lost
    tui::section_set_content(p->tui_section,
                             tui_actions::archive_progress_frame(label, last, {}, true));
  }

  // Hash the archive. Its size is known, so this is a bar, not a spinner.
  auto const hash{ tui_actions::sha256_tracked(partial.path(),
                                               p->tui_section,
                                               std::string(p->key.identity()),
                                               "hashing",
                                               filename) };
  auto const hex{ util_bytes_to_hex(hash.data(), hash.size()) };
  platform::atomic_rename(partial.path(), output_path);
  partial.release();

  // Generic: the line is a depot manifest or checksums entry, whose names end at a '/'.
  std::string const path_part{ ecfg->depot_prefix ? (*ecfg->depot_prefix + filename)
                                                  : output_path.generic_string() };

  eng.record_export_result(p->key, hex + "  " + path_part + "\n");
}

}  // namespace envy
