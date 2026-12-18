#pragma once

#include "activation.h"
#include "shell.h"

#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace envy {

class engine;
struct envy_meta;
struct manifest;
struct pkg;

// What `envy product <name>` prints and `envy bin` runs share: a product installed, its
// program found, its argv planned in the project's activation.

// `providers`, from the graph `eng` resolved, their closures installed in parallel.
void product_run_install(engine &eng, std::vector<pkg *> const &providers);

// The program a product or command runs (product_util_find_program): `owners` are the
// product and command names whose bin-dir wrappers it skips; `what` labels the error
// when a bare name is found nowhere. UTF-8 in and out.
std::string product_run_program(std::string const &value,
                                std::initializer_list<std::string_view> owners,
                                std::string_view what,
                                activation_anchor const &anchor,
                                envy_meta const &meta,
                                std::string const *path_list);

// Appended to "no package on this host provides 'name'" when COMMANDS runs `name`: a
// product ask never runs a command, so this says how that one runs, or that it doesn't
// here. Empty if COMMANDS has no `run` for `name`.
std::string product_run_command_hint(manifest const &m, std::string const &name);

// A tool as it execs: its argv, and the env it was planned from and runs in.
struct tool_plan {
  std::vector<std::string> argv;  // UTF-8, as shell_exec reads it
  shell_env_t live;
  shell_env_t to;
};

// Product `name` of `provider` rendered, its program resolved in the project's
// activation -- the one built here from the same engine. `verb` prefixes errors.
tool_plan product_run_plan(engine &eng,
                           manifest const &m,
                           pkg *provider,
                           std::string const &name,
                           std::string_view verb);

}  // namespace envy
