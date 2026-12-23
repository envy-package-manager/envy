#include "phase_export.h"

#include "engine.h"
#include "extract.h"
#include "pkg.h"
#include "sha256.h"
#include "trace.h"
#include "tui.h"
#include "tui_actions.h"
#include "util.h"

#include <chrono>
#include <filesystem>

namespace envy {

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

  bool const exportable{ [&] {
    auto const lua_acc{ p->lua.lock() };
    sol::object obj{ sol::state_view{ *lua_acc }["EXPORTABLE"] };
    return obj.valid() && obj.get_type() == sol::type::boolean && obj.as<bool>();
  }() };

  std::string const prefix{ exportable ? "pkg" : "fetch" };
  std::filesystem::path const entry_dir{ p->pkg_path.parent_path() };
  std::filesystem::path const source_dir{ entry_dir / prefix };

  if (!exportable && !std::filesystem::exists(source_dir / "envy-complete")) {
    throw_runtime_error({ "export: ",
                          p->key.identity(),
                          " fetches a git repository, and a fetch-only archive cannot carry "
                          "the clone; set EXPORTABLE = true to export the built package" });
  }

  {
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

  std::string const label{ "[" + std::string(p->key.identity()) + "]" };

  if (p->tui_section) {
    tui::section_set_content(
        p->tui_section,
        tui::section_frame{ .label = label,
                            .content = tui::spinner_data{
                                .text = "scanning...",
                                .start_time = std::chrono::steady_clock::now() } });
  }

  try {
    // The archive walks its source first, so every call carries the totals.
    extract_progress last;
    archive_create_tar_zst(
        output_path,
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
        });
    if (p->tui_section) {  // land the bar, as hashing does, so a finished row is not lost
      tui::section_set_content(p->tui_section,
                               tui_actions::archive_progress_frame(label, last, {}, true));
    }

    // Hash the archive. Its size is known, so this is a bar, not a spinner.
    auto const hash{ tui_actions::sha256_tracked(output_path,
                                                 p->tui_section,
                                                 std::string(p->key.identity())) };
    auto const hex{ util_bytes_to_hex(hash.data(), hash.size()) };

    std::string const path_part{ ecfg->depot_prefix ? (*ecfg->depot_prefix + filename)
                                                    : output_path.string() };

    eng.record_export_result(p->key, hex + "  " + path_part + "\n");
  } catch (...) {
    std::error_code ec;
    std::filesystem::remove(output_path, ec);
    throw;
  }
}

}  // namespace envy
