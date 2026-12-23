#include "phase_install.h"

#include "cache.h"
#include "engine.h"
#include "phase_verb.h"
#include "pkg.h"
#include "platform.h"
#include "product_util.h"
#include "trace.h"
#include "tree_hash.h"
#include "tui.h"
#include "tui_actions.h"
#include "util.h"

#include "sol/sol.hpp"

#include <chrono>
#include <filesystem>

namespace envy {
namespace {

bool directory_has_entries(std::filesystem::path const &dir) {
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || ec) { return false; }

  std::filesystem::directory_iterator it{ dir, ec };
  if (ec) {
    throw_runtime_error({ "Failed to enumerate directory ", dir, ": ", ec.message() });
  }

  std::filesystem::directory_iterator end_iter;
  for (; it != end_iter; ++it) { return true; }

  return false;
}

// Whether pkg/ now holds a payload. A populated pkg/ is it only if `pkg_written` (this
// run wrote it); otherwise a non-empty stage replaces whatever predates the run.
bool promote_stage_to_install(cache::scoped_entry_lock *lock, bool pkg_written) {
  auto const install_dir{ lock->install_dir() };
  auto const stage_dir{ lock->stage_dir() };

  if (pkg_written && directory_has_entries(install_dir)) {
    tui::debug("install: install dir already populated");
    return true;
  }

  if (directory_has_entries(stage_dir)) {
    tui::debug("install: promoting staged files");
    // A leftover here would be renamed over, so the promotion stops if it is still
    // there; everything else about the delete is the shared path's business.
    if (auto const ec{ tree_remove_insisting(install_dir) }) {
      throw std::filesystem::filesystem_error("install: cannot clear", install_dir, ec);
    }
    platform::atomic_rename(stage_dir, install_dir);
    return true;
  }

  return false;
}

}  // namespace

void run_install_phase(pkg *p, engine &eng) {
  phase_trace_scope const phase_scope{ p->cfg->identity,
                                       pkg_phase::pkg_install,
                                       std::chrono::steady_clock::now() };

  if (!p->lock) { return; }  // cache hit — no work to do

  cache::scoped_entry_lock::ptr_t lock{ std::move(p->lock) };
  std::filesystem::path const final_pkg_path{ lock->install_dir() };

  // INSTALL may read fetch/ directly, as STAGE does. The check is repeated here because a
  // process can open the files again while STAGE runs.
  tui_actions::await_release_tracked(lock->fetch_dir(), p->tui_section, p->cfg->identity);

  auto const lua_acc{ p->lua.lock() };
  sol::state_view lua_view{ *lua_acc };

  bool const produced{ [&] {
    sol::object const install{ lua_view["INSTALL"] };
    if (!install.valid()) {  // BUILD, which is handed install_dir, may have written pkg/
      return promote_stage_to_install(lock.get(),
                                      sol::object{ lua_view["BUILD"] }.valid());
    }
    if (phase_verb_run(
            { pkg_phase::pkg_install, "INSTALL", "Install" },
            install,
            { final_pkg_path, lock->stage_dir(), lock->fetch_dir(), lock->tmp_dir() },
            *lock,
            eng,
            p)) {
      // A script that left pkg/ empty (`chmod +x`) promotes stage; one that wrote it, not.
      promote_stage_to_install(lock.get(), true);
    }
    return true;
  }() };
  // First, as it names each product a package that produced nothing lacks.
  product_util_check_payload(p,
                             final_pkg_path,
                             produced,
                             lock->tmp_dir(),
                             lua_view.lua_state());
  if (!produced) {
    throw_runtime_error({ p->cfg->identity,
                          ": no payload: STAGE and BUILD left nothing, and there is no "
                          "INSTALL (`INSTALL = function() end` declares an empty one)" });
  }

  sol::object exportable_obj{ lua_view["EXPORTABLE"] };
  bool const exportable{ exportable_obj.valid() &&
                         exportable_obj.get_type() == sol::type::boolean &&
                         exportable_obj.as<bool>() };
  if (!exportable && !p->fetch_cloned) { lock->mark_preserve_fetch(); }
  lock->mark_install_complete();

  p->pkg_path = final_pkg_path;
}

}  // namespace envy
