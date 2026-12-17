#include "product_run.h"

#include "engine.h"
#include "env_ops.h"
#include "manifest.h"
#include "pkg.h"
#include "product_util.h"
#include "util.h"

#include <filesystem>
#include <system_error>

namespace envy {

pkg *product_run_install(engine &eng, pkg *provider) {
  eng.extend_dependencies_to_completion(provider);
  eng.wait_for_completion(provider->key);
  return provider;
}

std::filesystem::path product_run_bin_dir(activation_anchor const &anchor,
                                          envy_meta const &meta) {
  std::error_code ec;
  auto bin{ meta.bin ? std::filesystem::canonical(anchor.root / *meta.bin, ec)
                     : std::filesystem::path{} };
  return ec ? std::filesystem::path{} : bin;
}

std::string product_run_program(std::string const &value,
                                std::string const &supplier,
                                activation_anchor const &anchor,
                                envy_meta const &meta,
                                std::string const *path_list) {
  std::filesystem::path const named{ util_path_from_utf8(value) };
  if (named.has_parent_path()) {
    return named.is_absolute() ? value : util_path_to_utf8(anchor.root / named);
  }
  auto const bin{ product_run_bin_dir(anchor, meta) };
  auto const found{ product_util_find_program(value,
                                              supplier,
                                              path_list ? *path_list : std::string{},
                                              std::filesystem::current_path(),
                                              bin.empty() ? nullptr : &bin) };
  if (!found) {
    throw_runtime_error(
        { "product: '", supplier, "' runs '", value, "', not found on PATH" });
  }
  return *found;
}

tool_plan product_run_plan(engine &eng,
                           manifest const &m,
                           pkg *provider,
                           std::string const &name) {
  shell_env_t live{ shell_getenv() };
  auto const anchor{ activation_anchor_read(eng.cache_root(), m.manifest_path) };
  shell_env_t to{ activation_for_tool(eng, m, anchor, live, { provider }) };
  std::string program;
  auto argv{ product_util_run_argv(provider, name, anchor.root, &program) };
  argv.front() =
      product_run_program(argv.front(), program, anchor, m.meta, env_get(to, "PATH"));
  return { .argv = std::move(argv), .live = std::move(live), .to = std::move(to) };
}

}  // namespace envy
