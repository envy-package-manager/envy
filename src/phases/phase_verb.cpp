#include "phase_verb.h"

#include "engine.h"
#include "lua_ctx/lua_phase_context.h"
#include "lua_envy.h"
#include "lua_error_formatter.h"
#include "pkg.h"
#include "product_expand.h"
#include "tui.h"
#include "util.h"

#include <string>
#include <vector>

namespace envy {

bool phase_verb_run(phase_verb const &verb,
                    sol::object const &value,
                    std::initializer_list<std::filesystem::path> dirs,
                    cache::scoped_entry_lock const &lock,
                    engine &eng,
                    pkg *p) {
  sol::state_view lua{ value.lua_state() };

  auto const run_script{ [&](std::string const &script) {
    tui::debug("%s: shell script", verb.name);
    product_run_phase_script(p,
                             verb.phase,
                             verb.name,
                             verb.label,
                             script,
                             lock.stage_dir(),
                             lock.tmp_dir(),
                             lua.lua_state(),
                             p->tui_section,
                             eng.cache_root());
    return true;
  } };

  if (value.is<std::string>()) { return run_script(value.as<std::string>()); }
  if (!value.is<sol::protected_function>()) {
    throw_runtime_error({ verb.name,
                          " field must be nil, string",
                          verb.phase == pkg_phase::pkg_stage ? ", table" : "",
                          ", or function for ",
                          p->cfg->identity });
  }

  tui::debug("%s: function", verb.name);
  phase_context_guard const ctx_guard{ &eng,
                                       p,
                                       lua.lua_state(),
                                       lock.stage_dir(),
                                       nullptr,
                                       lock.tmp_dir() };
  std::vector<std::string> args;
  for (auto const &dir : dirs) { args.push_back(util_path_with_separator(dir)); }

  sol::object const result{ call_lua_function_with_enriched_errors(p, verb.name, [&] {
    return value.as<sol::protected_function>()(
        sol::as_args(args),
        sol::object{ lua.registry()[ENVY_OPTIONS_RIDX] });
  }) };
  if (!result.valid()) { return false; }
  if (!result.is<std::string>()) {
    throw_runtime_error({ verb.name,
                          " function for ",
                          p->cfg->identity,
                          " must return nil or string, got ",
                          sol::type_name(lua.lua_state(), result.get_type()) });
  }
  return run_script(result.as<std::string>());
}

}  // namespace envy
