#pragma once

#include "cache.h"
#include "pkg_phase.h"

#include "sol/forward.hpp"

#include <filesystem>
#include <initializer_list>

namespace envy {

class engine;
struct pkg;

struct phase_verb {
  pkg_phase phase;
  char const *name;   // the spec's global, "BUILD"
  char const *label;  // starts a failed script's message, "Build"
};

// Runs a STAGE, BUILD or INSTALL `value` in work/stage/: a string as a shell script; a
// function on `dirs` and the options, then the script it returned, if any. Any other value
// or return throws. True if a script ran. The caller holds the package's Lua lock.
bool phase_verb_run(phase_verb const &verb,
                    sol::object const &value,
                    std::initializer_list<std::filesystem::path> dirs,
                    cache::scoped_entry_lock const &lock,
                    engine &eng,
                    pkg *p);

}  // namespace envy
