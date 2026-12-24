#include "sol_util.h"

#include "blake3_util.h"
#include "embedded_lua.h"
#include "sha256.h"
#include "util.h"

#include <algorithm>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace envy {

sol::protected_function_result sol_util_run_bytecode(
    sol::state_view lua,
    std::span<unsigned char const> bytecode) {
  return lua.safe_script(
      std::string_view{ reinterpret_cast<char const *>(bytecode.data()), bytecode.size() },
      sol::script_pass_on_error,
      "=embedded bytecode",  // names load errors; chunks keep their own
      sol::load_mode::binary);
}

sol::object sol_util_deserialize_options(sol::state_view lua,
                                         std::string const &serialized) {
  sol::protected_function_result result{ lua.safe_script("return " + serialized,
                                                         sol::script_pass_on_error) };
  if (!result.valid()) {
    sol::error err = result;
    throw_runtime_error({ "Failed to deserialize options: ", err.what() });
  }
  return result.get<sol::object>();
}

namespace {

// What a protected call reports for an error nothing caught. sol's own handler reads only
// strings, and says "unknown error" for a table or userdata that can describe itself.
int describe_uncaught_error(lua_State *L) noexcept {
  luaL_traceback(L, L, luaL_tolstring(L, 1, nullptr), 1);
  return 1;
}

}  // namespace

sol_state_ptr sol_util_make_lua_state() {
  auto lua{ std::make_unique<sol::state>() };
  lua->open_libraries(sol::lib::base,
                      sol::lib::package,
                      sol::lib::coroutine,
                      sol::lib::string,
                      sol::lib::os,
                      sol::lib::math,
                      sol::lib::table,
                      sol::lib::debug,
                      sol::lib::bit32,
                      sol::lib::io);
  (*lua)["os"]["setlocale"] = sol::lua_nil;  // process-wide: every package would feel it

  if (sol::protected_function_result const r{
          sol_util_run_bytecode(*lua, embedded::kLuaPrelude) };
      !r.valid()) {
    throw_runtime_error({ "Lua prelude: ", r.get<sol::error>().what() });
  }
  sol::protected_function::set_default_handler(
      sol::object{ *lua, sol::in_place, &describe_uncaught_error });

  return lua;
}

void sol_util_throw_wrong_type(std::string_view context,
                               std::string_view key,
                               std::string_view expected) {
  throw_runtime_error({ context, ": ", key, " must be a ", expected });
}

void sol_util_throw_missing(std::string_view context, std::string_view key) {
  throw_runtime_error({ context, ": ", key, " is required" });
}

std::string sol_util_dump_table(sol::table const &tbl) {
  std::string result{ "{" };
  bool first{ true };
  for (auto const &pair : tbl) {
    if (!first) { result += ", "; }
    first = false;

    if (pair.first.is<std::string>()) {
      result += pair.first.as<std::string>();
    } else if (pair.first.is<int>()) {
      result += "[" + std::to_string(pair.first.as<int>()) + "]";
    } else {
      result += "?";
    }

    result += "=";
    if (pair.second.is<std::string>()) {
      std::string val{ pair.second.as<std::string>() };
      if (val.size() > 40) { val = val.substr(0, 37) + "..."; }
      result += "\"" + val + "\"";
    } else if (pair.second.is<sol::table>()) {
      result += "{...}";
    } else {
      result += sol::type_name(pair.first.lua_state(), pair.second.get_type());
    }
  }
  result += "}";
  return result;
}

std::optional<std::string> sol_util_get_sha256(sol::table const &table,
                                               std::string_view context) {
  auto sha256{ sol_util_get_optional<std::string>(table, "sha256", context) };
  if (sha256 && sha256->empty()) {
    throw_runtime_error({ context, ": sha256 cannot be empty" });
  }
  return sha256;
}

std::vector<std::pair<lua_Integer, sol::object>> sol_util_indexed(sol::table const &list,
                                                                  std::string_view what) {
  std::vector<std::pair<lua_Integer, sol::object>> items;
  for (auto const &[key, value] : list) {
    lua_State *const L{ key.lua_state() };
    key.push();
    lua_Integer const index{ lua_isinteger(L, -1) ? lua_tointeger(L, -1) : 0 };
    if (index < 1) {
      std::string const shown{ luaL_tolstring(L, -1, nullptr) };
      lua_pop(L, 2);
      throw_runtime_error({ what, " must be a list; it has the key '", shown, "'" });
    }
    lua_pop(L, 1);
    items.emplace_back(index, value);
  }
  util_sort(items, [](auto const &a, auto const &b) { return a.first < b.first; });
  return items;
}

std::vector<sol::object> sol_util_list(sol::table const &list, std::string_view what) {
  std::vector<sol::object> values;
  for (auto &[index, value] : sol_util_indexed(list, what)) {
    values.push_back(std::move(value));
    if (index != static_cast<lua_Integer>(values.size())) {
      throw_runtime_error({ what, " must not have holes: [", values.size(), "] is nil" });
    }
  }
  return values;
}

std::vector<std::string> sol_util_platforms(sol::object const &obj,
                                            std::string_view what) {
  if (!obj.valid() || obj.get_type() == sol::type::lua_nil) { return {}; }
  if (obj.get_type() != sol::type::table) {
    throw_runtime_error({ what, " must be a list of strings" });
  }
  constexpr std::string_view kOs[]{ "darwin", "linux", "windows" };
  constexpr std::string_view kArch[]{ "x86_64", "arm64" };
  std::vector<std::string> names;
  for (auto const &elem : sol_util_list(obj.as<sol::table>(), what)) {
    if (elem.get_type() != sol::type::string) {
      throw_runtime_error({ what, " must be a list of strings" });
    }
    std::string name{ elem.as<std::string>() };
    std::string_view const v{ name };
    std::size_t const dash{ v.find('-') };
    if (std::ranges::find(kOs, v.substr(0, dash)) == std::end(kOs) ||
        (dash != std::string_view::npos &&
         std::ranges::find(kArch, v.substr(dash + 1)) == std::end(kArch))) {
      throw_runtime_error(
          { what,
            ": unknown platform '",
            name,
            "'; one is darwin, linux or windows, optionally with -x86_64 or -arm64",
            name == "posix" ? " ('posix' is @envy platforms' word: list darwin and linux)"
            : name == "all" ? " (for all of them, leave platforms out)"
                            : "" });
    }
    names.push_back(std::move(name));
  }
  return names;
}

std::vector<std::string> sol_util_get_string_list(sol::table const &table,
                                                  std::string_view key,
                                                  std::string_view context) {
  auto const list{ sol_util_get_optional<sol::table>(table, key, context) };
  if (!list) { return {}; }

  std::string const what{ std::string{ context } + ": " + std::string{ key } };
  std::vector<std::string> values;
  for (auto const &elem : sol_util_list(*list, what)) {
    if (!elem.is<std::string>() || elem.as<std::string>().empty()) {
      throw_runtime_error(
          { what, "[", values.size() + 1, "] must be a non-empty string" });
    }
    values.push_back(elem.as<std::string>());
  }
  return values;
}

std::string_view sol_util_string_arg(sol::stack_object arg, std::string_view fn) {
  lua_State *const L{ arg.lua_state() };
  int const type{ lua_type(L, arg.stack_index()) };
  if (type != LUA_TSTRING) {
    throw_runtime_error({ fn, ": expected a string, got ", lua_typename(L, type) });
  }
  std::size_t len;
  char const *const s{ lua_tolstring(L, arg.stack_index(), &len) };
  return { s, len };
}

void sol_util_reject_unknown_keys(sol::table const &table,
                                  std::span<std::string_view const> allowed,
                                  std::string_view context) {
  for (auto const &[key, value] : table) {
    if (!key.is<std::string>() || value.get_type() == sol::type::lua_nil) { continue; }
    std::string const name{ key.as<std::string>() };
    if (std::ranges::find(allowed, name) != allowed.end()) { continue; }

    std::string list;
    for (auto const &a : allowed) {
      if (!list.empty()) { list += ", "; }
      list += a;
    }
    throw_runtime_error(
        { context, ": unknown key '", name, "'; allowed keys are ", list });
  }
}

namespace {

// The source lines the function at `index` is on, for all their comments: unlike bytecode
// they don't change with the Lua compiling them, or what the file holds above them.
std::string function_text(lua_State *L, int const index) {
  lua_Debug at{};
  lua_pushvalue(L, index);
  lua_getinfo(L, ">S", &at);
  std::string_view const chunk{ at.source, at.srclen };
  std::string const where{ std::string{ chunk } + ':' + std::to_string(at.linedefined) };
  if (chunk.starts_with('=')) { return where; }  // compiled in: envy's own, or C

  std::string const file{
    chunk.starts_with('@') ? util_read_file_or_empty(util_path_from_utf8(chunk.substr(1)))
                           : std::string{ chunk }
  };
  std::string_view rest{ file };
  std::string out;
  for (int line{ 1 }; !rest.empty(); ++line) {
    auto const end{ std::min(rest.find('\n'), rest.size() - 1) + 1 };
    bool const whole{ at.linedefined == 0 };  // a chunk itself
    if (whole || (line >= at.linedefined && line <= at.lastlinedefined)) {
      out.append(rest.substr(0, end));
    }
    rest.remove_prefix(end);
  }
  return out.empty() ? where : out;
}

// One value of sol_util_fingerprint's walk, appended to `out` so that no two read alike.
// `seen`: the tables and functions so far; one met again is its position there.
void fingerprint(lua_State *L,
                 int const index,
                 std::filesystem::path const &root,
                 std::vector<void const *> &seen,
                 std::vector<std::filesystem::path> *files,
                 std::string &out) {
  auto const text{ [&](std::string_view s) {
    (out += std::to_string(s.size()) + ":").append(s);
  } };
  int const type{ lua_type(L, index) };
  (out += std::to_string(type)) += ' ';

  if (type == LUA_TBOOLEAN) { out += lua_toboolean(L, index) ? '1' : '0'; }
  if (type == LUA_TNUMBER || type == LUA_TSTRING) {
    lua_pushvalue(L, index);  // lua_tolstring converts a number in place
    std::size_t size{ 0 };
    char const *const s{ lua_tolstring(L, -1, &size) };
    std::string const value{ s, size };
    lua_pop(L, 1);
    auto const path{ util_path_from_utf8(type == LUA_TSTRING ? value : std::string{}) };
    std::error_code ec;
    if (auto const inside{ path.is_absolute() && std::filesystem::is_regular_file(path, ec)
                               ? util_path_inside(path, root)
                               : std::nullopt }) {
      auto const digest{ sha256(path) };
      if (files) { files->push_back(path); }
      text(inside->generic_string());
      out += util_bytes_to_hex(digest.data(), digest.size());
    } else {
      text(value);
    }
  }
  if (type != LUA_TTABLE && type != LUA_TFUNCTION) { return; }

  void const *const self{ lua_topointer(L, index) };
  if (auto const it{ std::ranges::find(seen, self) }; it != seen.end()) {
    out += '#' + std::to_string(it - seen.begin());
    return;
  }
  seen.push_back(self);
  auto const reserve{ [L] {
    if (!lua_checkstack(L, 8)) { throw_runtime_error({ "too much captured to hash" }); }
  } };
  reserve();

  if (type == LUA_TTABLE) {
    std::vector<std::pair<std::string, int>> keys;  // where each sits on the stack
    int const base{ lua_gettop(L) };
    for (lua_pushnil(L); lua_next(L, index);) {
      lua_pop(L, 1);
      reserve();
      lua_pushvalue(L, -1);
      std::string key;
      fingerprint(L, lua_gettop(L), root, seen, files, key);
      keys.emplace_back(std::move(key), lua_gettop(L) - 1);
    }
    util_sort(keys);
    for (auto const &[key, at] : keys) {
      out += key;
      lua_pushvalue(L, at);
      lua_rawget(L, index);
      fingerprint(L, lua_gettop(L), root, seen, files, out);
      lua_pop(L, 1);
    }
    lua_settop(L, base);
    out += '.';
    return;
  }

  std::string const lines{ function_text(L, index) };
  text(lines);
  if (lines.find("PROJECT_ROOT") != std::string::npos) { text(root.generic_string()); }
  for (int i{ 1 }; lua_getupvalue(L, index, i); ++i) {
    lua_pushglobaltable(L);
    bool const globals{ lua_rawequal(L, -1, -2) != 0 };
    lua_pop(L, 1);
    if (!globals) { fingerprint(L, lua_gettop(L), root, seen, files, out); }
    lua_pop(L, 1);
  }
  out += '.';
}

}  // namespace

std::string sol_util_fingerprint(sol::object const &value,
                                 std::filesystem::path const &project_root,
                                 std::vector<std::filesystem::path> *files) {
  lua_State *const L{ value.lua_state() };
  value.push(L);
  std::vector<void const *> seen;
  std::string out;
  fingerprint(L, lua_gettop(L), project_root, seen, files, out);
  lua_pop(L, 1);
  auto const digest{ blake3_hash(out.data(), out.size()) };
  return util_bytes_to_hex(digest.data(), digest.size());
}

}  // namespace envy
