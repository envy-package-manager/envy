#include "phase_build.h"

#include "cache.h"
#include "engine.h"
#include "phase_verb.h"
#include "pkg.h"
#include "trace.h"

#include "sol/sol.hpp"

#include <chrono>

namespace envy {

void run_build_phase(pkg *p, engine &eng) {
  phase_trace_scope const phase_scope{ p->cfg->identity,
                                       pkg_phase::pkg_build,
                                       std::chrono::steady_clock::now() };
  auto const *const lock{ p->lock.get() };
  if (!lock) { return; }  // cache hit

  auto const lua_acc{ p->lua.lock() };
  if (sol::object const build{ sol::state_view{ *lua_acc }["BUILD"] }; build.valid()) {
    phase_verb_run(
        { pkg_phase::pkg_build, "BUILD", "Build" },
        build,
        { lock->install_dir(), lock->stage_dir(), lock->fetch_dir(), lock->tmp_dir() },
        *lock,
        eng,
        p);
  }
}

}  // namespace envy
