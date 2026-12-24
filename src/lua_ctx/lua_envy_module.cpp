#include "lua_envy_module.h"

#include "util.h"

#include <algorithm>
#include <stdexcept>

namespace envy {

namespace {

namespace fs = std::filesystem;

std::string prefix(std::string_view fn) { return std::string{ fn } + ": "; }

// Lua's own type name, so a refusal reads like the interpreter's own errors.
char const *lua_type_name(sol::object const &o) {
  return lua_typename(o.lua_state(), static_cast<int>(o.get_type()));
}

constexpr char kBundleKey[]{ "ENVY_BUNDLE" };

bool has_value(sol::object const &o) {
  return o.valid() && o.get_type() != sol::type::lua_nil;
}

// What `fn` calls globals: its _ENV upvalue, which only a function using some has.
sol::table globals_of(sol::function const &fn) {
  lua_State *const L{ fn.lua_state() };
  fn.push();
  int const at{ lua_gettop(L) };
  for (int i{ 1 };; ++i) {
    char const *const name{ lua_getupvalue(L, at, i) };
    if (!name) {
      lua_settop(L, at - 1);
      return sol::state_view{ L }.globals();
    }
    if (std::string_view{ name } == "_ENV" && lua_istable(L, -1)) {
      sol::table env{ L, -1 };
      lua_settop(L, at - 1);
      return env;
    }
    lua_pop(L, 1);
  }
}

// What a module's sandbox falls through to: the caller's globals, and `ENVY_BUNDLE` on a
// layer of its own so a module that returns nothing hands back only what it assigned.
// `ENVY_BUNDLE` is always the bundle this load resolved -- never the one the caller came
// from, which the chain below would otherwise hand down.
sol::table module_fallback(sol::state_view lua,
                           sol::table const &caller_scope,
                           lua_module_bundle const *from) {
  if (from) {
    sol::table info{ lua.create_table_with("identity",
                                           from->identity,
                                           "root",
                                           util_normalized_path(from->root)) };
    if (from->alias) { info["alias"] = *from->alias; }
    sol::environment shim{ lua, sol::create, caller_scope };
    shim[kBundleKey] = info;  // raw, so it shadows whatever the caller's chain carries
    return shim;
  }

  // No bundle to name, and nothing to hide: chain straight through, as every load that
  // starts outside a bundle does. Assigning nil would not shadow -- `__index` fires on it.
  if (!has_value(caller_scope[kBundleKey])) { return caller_scope; }

  sol::table mt{ lua.create_table() };
  mt.set_function("__index",
                  [caller_scope](sol::table, sol::object const &key) -> sol::object {
                    return key.is<std::string>() && key.as<std::string>() == kBundleKey
                               ? sol::object{ sol::lua_nil }
                               : caller_scope.get<sol::object>(key);
                  });
  sol::table blind{ lua.create_table() };
  blind[sol::metatable_key] = mt;
  return blind;
}

}  // namespace

std::string lua_module_subpath(std::string const &module_path,
                               std::string_view fn,
                               std::string const &scope) {
  auto const reject{ [&](std::string const &why) {
    return std::runtime_error(prefix(fn) + "invalid module path '" + module_path +
                              "' for " + scope + ": " + why);
  } };

  if (module_path.empty()) { throw reject("path is empty"); }
  if (module_path.front() == '.' || module_path.back() == '.') {
    throw reject("a leading or trailing '.' does not separate modules");
  }
  if (module_path.find_first_of("/\\") != std::string::npos) {
    throw reject("write Lua dot syntax ('lib.common'), not path separators");
  }
  if (module_path.find("..") != std::string::npos) {
    throw reject("'..' cannot reach outside " + scope);
  }

  std::string subpath{ module_path };
  std::replace(subpath.begin(), subpath.end(), '.', '/');
  return subpath;
}

fs::path lua_module_path_under(fs::path const &root,
                               std::string const &subpath,
                               std::string_view fn,
                               std::string const &module_path,
                               std::string const &scope) {
  fs::path const base{ root.lexically_normal() };
  fs::path const full{ (base / (subpath + ".lua")).lexically_normal() };
  if (auto const rel{ full.lexically_relative(base) };
      rel.empty() || *rel.begin() == "..") {
    throw_runtime_error(
        { prefix(fn), "module '", module_path, "' resolves outside ", scope, ": ", full });
  }
  return full;
}

sol::table lua_module_load(sol::state_view lua,
                           fs::path const &full_path,
                           std::string_view fn,
                           std::string const &module_path,
                           sol::table const &caller_scope,
                           lua_module_bundle const *from) {
  if (!fs::exists(full_path)) {
    throw_runtime_error({ prefix(fn), "file not found: ", full_path });
  }

  auto const bytes{ util_load_file(full_path) };
  std::string const content{ reinterpret_cast<char const *>(bytes.data()), bytes.size() };

  sol::load_result chunk{ lua.load(content, "@" + full_path.string()) };
  if (!chunk.valid()) {
    sol::error const err = chunk;
    throw_runtime_error({ prefix(fn), "load error: ", err.what() });
  }

  // Assigned globals land here, not in the caller's; the caller's show through.
  sol::environment env{ lua, sol::create, module_fallback(lua, caller_scope, from) };
  sol::protected_function fnc{ chunk };
  sol::set_environment(env, fnc);

  sol::protected_function_result const result{ fnc() };
  if (!result.valid()) {
    sol::error const err = result;
    throw_runtime_error({ prefix(fn), "exec error: ", err.what() });
  }

  sol::object const ret{ result.return_count() ? result.get<sol::object>(0)
                                               : sol::object{} };
  if (!ret.valid() || ret.get_type() == sol::type::lua_nil) { return env; }
  if (!ret.is<sol::table>()) {
    throw_runtime_error({ prefix(fn),
                          "module '",
                          module_path,
                          "' returned a ",
                          lua_type_name(ret),
                          "; a module returns a table or nothing" });
  }
  return ret.as<sol::table>();
}

lua_module_caller lua_module_caller_of(lua_State *L, std::string_view fn) {
  lua_Debug ar{};
  for (int level{ 1 }; lua_getstack(L, level, &ar); ++level) {  // 0 is the envy function
    lua_getinfo(L, "S", &ar);
    if (std::string_view{ ar.what } == "C") { continue; }

    std::string_view source{ ar.source, ar.srclen };
    if (source.starts_with('@')) { source.remove_prefix(1); }  // file-source prefix

    lua_getinfo(L, "f", &ar);
    sol::function const caller{ sol::stack::pop<sol::function>(L) };
    return { .file = fs::absolute(fs::path{ source }), .scope = globals_of(caller) };
  }
  throw_runtime_error({ prefix(fn), "cannot determine caller's source file" });
}

void lua_envy_loadenv_install(sol::table &envy_table) {
  envy_table["loadenv"] = [](std::string const &module_path,
                             sol::this_state L) -> sol::table {
    constexpr std::string_view kFn{ "envy.loadenv" };
    if (module_path.empty()) {
      throw_runtime_error({ kFn, ": path must be a non-empty string" });
    }

    // Looser than its siblings: anchored on the caller's own file, and a separator here
    // has always worked. Containment is not -- `operator/` would adopt `/tmp/x` whole.
    std::string subpath{ module_path };
    std::replace(subpath.begin(), subpath.end(), '.', '/');

    auto const caller{ lua_module_caller_of(L, kFn) };
    fs::path const full_path{ lua_module_path_under(caller.file.parent_path(),
                                                    subpath,
                                                    kFn,
                                                    module_path,
                                                    "the calling file's directory") };
    return lua_module_load(L, full_path, kFn, module_path, caller.scope);
  };
}

}  // namespace envy
