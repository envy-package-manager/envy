#include "phase_stage.h"

#include "cache.h"
#include "engine.h"
#include "extract.h"
#include "lua_ctx/lua_envy_extract.h"
#include "phase_verb.h"
#include "pkg.h"
#include "trace.h"
#include "tui_actions.h"
#include "util.h"

#include "sol/sol.hpp"

#include <chrono>
#include <filesystem>
#include <string>

namespace envy {
namespace {

// STAGE = {...}: fetch/'s archives and loose files. A git checkout, all work/stage/ holds
// this early, is out of the options' reach, so one meant for it alone must not pass.
void run_declarative_stage(extract_options options,
                           cache::scoped_entry_lock &lock,
                           pkg *p) {
  std::string const checkout{ [&] {
    std::string first;
    for (auto const &e : std::filesystem::directory_iterator(lock.stage_dir())) {
      std::string name{ e.path().filename().string() };
      if (first.empty() || name < first) { first = std::move(name); }
    }
    return first;
  }() };
  auto const refuse_if{ [&](bool misses, char const *key) {
    if (checkout.empty() || !misses) { return; }
    throw_runtime_error({ "STAGE of ",
                          p->cfg->identity,
                          ": '",
                          key,
                          "' does not apply to git checkout '",
                          checkout,
                          "', which is staged whole; use a STAGE function" });
  } };

  refuse_if(!options.selectors.empty(), "only");
  options.newest = &lock.source_date();
  options.directories = true;
  auto const unpacked{ extract_all_archives(lock.fetch_dir(),
                                            lock.stage_dir(),
                                            options,
                                            p->cfg->identity,
                                            p->tui_section) };
  refuse_if(options.strip_components > 0 && unpacked == 0, "strip");
}

}  // namespace

void run_stage_phase(pkg *p, engine &eng) {
  phase_trace_scope const phase_scope{ p->cfg->identity,
                                       pkg_phase::pkg_stage,
                                       std::chrono::steady_clock::now() };

  auto *const lock{ p->lock.get() };
  if (!lock) { return; }  // cache hit

  // Every file in fetch/ is released before STAGE reads it, whichever path put it there
  // (fetch, envy.commit_fetch, a depot import, an earlier run). This runs before the Lua
  // lock is taken, so the package's Lua state stays free during a wait.
  tui_actions::await_release_tracked(lock->fetch_dir(), p->tui_section, p->cfg->identity);

  auto const lua_acc{ p->lua.lock() };
  sol::object const stage{ sol::state_view{ *lua_acc }["STAGE"] };

  if (!stage.valid()) {
    run_declarative_stage({}, *lock, p);
  } else if (stage.get_type() == sol::type::table) {
    run_declarative_stage(lua_envy_extract_parse_opts(stage.as<sol::table>(),
                                                      "STAGE of " + p->cfg->identity),
                          *lock,
                          p);
  } else {
    phase_verb_run({ pkg_phase::pkg_stage, "STAGE", "Stage" },
                   stage,
                   { lock->fetch_dir(), lock->stage_dir(), lock->tmp_dir() },
                   *lock,
                   eng,
                   p);
  }
}

}  // namespace envy
