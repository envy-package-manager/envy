#pragma once

#include "activation.h"
#include "shell.h"

#include <filesystem>
#include <string>
#include <vector>

namespace envy {

class engine;
struct envy_meta;
struct manifest;
struct pkg;

// What `envy product <name>` prints and `envy bin` runs share: a product installed, its
// program found, its argv planned in the project's activation.

// `provider`, a product's in the graph `eng` resolved, its closure installed.
pkg *product_run_install(engine &eng, pkg *provider);

// The project's bin dir, canonical; empty without one, or while it does not exist.
std::filesystem::path product_run_bin_dir(activation_anchor const &anchor,
                                          envy_meta const &meta);

// The program a product or command runs: an absolute path as is (every cache-managed
// path); a relative one anchors at the project root, where SETUP runs; a bare name is
// searched on `path_list` from the cwd the tool inherits. `supplier` is the product
// whose value or command put it there. UTF-8 in and out.
std::string product_run_program(std::string const &value,
                                std::string const &supplier,
                                activation_anchor const &anchor,
                                envy_meta const &meta,
                                std::string const *path_list);

// A tool as it execs: its argv, and the env it was planned from and runs in.
struct tool_plan {
  std::vector<std::string> argv;  // UTF-8, as shell_exec reads it
  shell_env_t live;
  shell_env_t to;
};

// Product `name` of `provider` rendered, its program resolved in the project's
// activation -- the one built here from the same engine.
tool_plan product_run_plan(engine &eng,
                           manifest const &m,
                           pkg *provider,
                           std::string const &name);

}  // namespace envy
