#pragma once

#include "sol/sol.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace envy {

// Lua dot syntax ("lib.common") to a relative path, refusing every spelling that could
// escape: `.etc.passwd` built an absolute path, which `operator/` adopts whole.
std::string lua_module_subpath(std::string const &module_path,
                               std::string_view fn,
                               std::string const &scope);

// `root / <subpath>.lua`, asserted to stay under `root` -- the other input to the join.
std::filesystem::path lua_module_path_under(std::filesystem::path const &root,
                                            std::string const &subpath,
                                            std::string_view fn,
                                            std::string const &module_path,
                                            std::string const &scope);

// A module's `ENVY_BUNDLE`. `alias` is what the calling file called the bundle, absent
// when it was reached by identity.
struct lua_module_bundle {
  std::string identity;
  std::optional<std::string> alias;
  std::filesystem::path root;
};

// Execute `full_path` in a sandbox and hand back what it returned: its table, or the
// globals it assigned when it returned nothing -- the rule `require` already teaches.
// `caller_scope` is what the sandbox falls through to, so a module reads the globals of
// the file that loaded it.
sol::table lua_module_load(sol::state_view lua,
                           std::filesystem::path const &full_path,
                           std::string_view fn,
                           std::string const &module_path,
                           sol::table const &caller_scope,
                           lua_module_bundle const *from = nullptr);

// The Lua code that called us: the nearest Lua frame, not the C one between that
// pcall(envy.loadenv, ...) puts there.
struct lua_module_caller {
  std::filesystem::path file;  // absolute: a chunk name can be a lone filename

  // The globals that file writes to: a subproject assigns into its own sandbox, not _G,
  // and every sandbox chains to _G anyway.
  sol::table scope;
};
lua_module_caller lua_module_caller_of(lua_State *L, std::string_view fn);

// envy.loadenv(module): a module path resolved against the calling file's directory.
void lua_envy_loadenv_install(sol::table &envy_table);

}  // namespace envy
