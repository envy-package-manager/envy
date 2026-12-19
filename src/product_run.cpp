#include "product_run.h"

#include "engine.h"
#include "env_ops.h"
#include "manifest.h"
#include "pkg.h"
#include "platform.h"
#include "product_util.h"
#include "util.h"

#include <filesystem>
#include <system_error>
#include <variant>

namespace envy {

void product_run_install(engine &eng, std::vector<pkg *> const &providers) {
  for (pkg *p : providers) { eng.extend_dependencies_to_completion(p); }
  for (pkg *p : providers) { eng.wait_for_completion(p->key); }
}

std::string product_run_program(std::string const &value,
                                std::initializer_list<std::string_view> owners,
                                std::string_view what,
                                activation_anchor const &anchor,
                                envy_meta const &meta,
                                std::string const *path_list) {
  auto const bin{ envy_meta_bin_dir(anchor.root, meta) };
  auto found{ product_util_find_program(value,
                                        owners,
                                        anchor.root,
                                        path_list ? *path_list : std::string{},
                                        std::filesystem::current_path(),
                                        bin.empty() ? nullptr : &bin) };
  if (!found) { throw_runtime_error({ what, " runs '", value, "', not found on PATH" }); }
  return std::move(*found);
}

std::string product_run_command_hint(manifest const &m, std::string const &name) {
  project_command const *const c{ m.find_command(name) };
  if (!c || std::holds_alternative<project_command::product>(c->run)) { return {}; }
  std::string const is{ "; COMMANDS[\"" + name + "\"] is a command, not a product" };
  auto const os{ platform::os_name() };
  auto const arch{ platform::arch_name() };
  return util_platform_matches(c->platforms, os, arch)
             ? is + ": run it with envy bin " + name + " -- <args>"
             : is + ", and doesn't run on " + std::string{ os } + "-" +
                   std::string{ arch };
}

tool_plan product_run_plan(engine &eng,
                           manifest const &m,
                           pkg *provider,
                           std::string const &name,
                           std::string_view verb) {
  shell_env_t live{ shell_getenv() };
  auto const anchor{ activation_anchor_read(eng.cache_root(), m.manifest_path) };
  shell_env_t to{ activation_for_tool(eng, m, anchor, live, { provider }) };
  std::string program;
  auto argv{ product_util_run_argv(provider, name, anchor.root, &program) };
  argv.front() = product_run_program(argv.front(),
                                     { program },
                                     std::string{ verb } + ": '" + name + "'",
                                     anchor,
                                     m.meta,
                                     env_get(to, "PATH"));
  return { .argv = std::move(argv), .live = std::move(live), .to = std::move(to) };
}

}  // namespace envy
