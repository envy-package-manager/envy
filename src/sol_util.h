#pragma once

#include "sol/sol.hpp"

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace envy {

using sol_state_ptr = std::unique_ptr<sol::state>;
sol_state_ptr sol_util_make_lua_state();  // with std libs

// Serialized options as a fresh Lua value in the state that will see them -- not always
// the owner's: a custom fetch runs in its parent's.
sol::object sol_util_deserialize_options(sol::state_view lua,
                                         std::string const &serialized);

// Runs Lua that envy_luac compiled at build time (src/resources/lua/, embedded_lua.h);
// returns what the chunk returns, or its error, as safe_script would.
sol::protected_function_result sol_util_run_bytecode(
    sol::state_view lua,
    std::span<unsigned char const> bytecode);

// Owns a Lua state plus the mutex serializing access to it. lock() is the only path
// to the state, so unsynchronized cross-thread access is structurally impossible.
// Policy: acquire the accessor once at the entry point of any Lua interaction, hold
// it for the interaction's full extent (including protected_function calls), and
// pass sol views/objects down the call stack — never re-lock deeper in.
class sol_state_guard {
 public:
  class accessor {
   public:
    accessor(std::mutex &m, sol::state *s) : lock_{ m }, state_{ s } {}
    explicit operator bool() const { return state_ != nullptr; }
    sol::state &operator*() const { return *state_; }
    sol::state *operator->() const { return state_; }

   private:
    std::unique_lock<std::mutex> lock_;
    sol::state *state_;
  };

  sol_state_guard() = default;
  sol_state_guard(std::nullptr_t) {}
  sol_state_guard(sol_state_ptr state) : state_{ std::move(state) } {}

  accessor lock() const { return { mutex_, state_.get() }; }

  // Whether `L` belongs to this state; reads without the lock, so call only after set().
  bool owns(lua_State *L) const {
    return state_ && L && state_->lua_state() == sol::main_thread(L, L);
  }

  void set(sol_state_ptr state) {
    std::lock_guard const l{ mutex_ };
    state_ = std::move(state);
  }

 private:
  mutable std::mutex mutex_;
  sol_state_ptr state_;
};

namespace detail {

template <typename T>
constexpr std::string_view type_name_for_error() {
  if constexpr (std::is_same_v<T, bool>) {
    return "boolean";
  } else if constexpr (std::is_same_v<T, std::string>) {
    return "string";
  } else if constexpr (std::is_same_v<T, sol::table>) {
    return "table";
  } else if constexpr (std::is_same_v<T, sol::protected_function> ||
                       std::is_same_v<T, sol::function>) {
    return "function";
  } else if constexpr (std::is_integral_v<T> || std::is_floating_point_v<T>) {
    return "number";
  } else {
    return "value";
  }
}

}  // namespace detail

// Render a table as "{k=v, ...}" for diagnostics; string values over 40 chars elide.
std::string sol_util_dump_table(sol::table const &tbl);

// Out of line so the message building never lands in a template instantiation.
[[noreturn]] void sol_util_throw_wrong_type(std::string_view context,
                                            std::string_view key,
                                            std::string_view expected);
[[noreturn]] void sol_util_throw_missing(std::string_view context, std::string_view key);

template <typename T>
std::optional<T> sol_util_get_optional(sol::table const &table,
                                       std::string_view key,
                                       std::string_view context) {
  sol::optional<sol::object> obj = table[key];
  if (!obj || !obj->valid() || obj->get_type() == sol::type::lua_nil) {
    return std::nullopt;
  }

  if (!obj->is<T>()) {
    sol_util_throw_wrong_type(context, key, detail::type_name_for_error<T>());
  }

  return obj->as<T>();
}

template <typename T>
T sol_util_get_required(sol::table const &table,
                        std::string_view key,
                        std::string_view context) {
  sol::optional<sol::object> obj = table[key];
  if (!obj || !obj->valid() || obj->get_type() == sol::type::lua_nil) {
    sol_util_throw_missing(context, key);
  }

  if (!obj->is<T>()) {
    sol_util_throw_wrong_type(context, key, detail::type_name_for_error<T>());
  }

  return obj->as<T>();
}

template <typename T>
T sol_util_get_or_default(sol::table const &table,
                          std::string_view key,
                          T const &default_value,
                          std::string_view context) {
  auto opt{ sol_util_get_optional<T>(table, key, context) };
  return opt.value_or(default_value);
}

// `list`'s entries by ascending index, nil holes skipped. The one ordered walk: `#` stops
// at whichever hole it likes, and lua_next visits hashed indices in any order.
std::vector<std::pair<lua_Integer, sol::object>> sol_util_indexed(sol::table const &list,
                                                                  std::string_view what);

// `list`'s entries, exactly [1]..[n]: throws at the first hole, or what follows an
// `x and y or nil` would silently drop.
std::vector<sol::object> sol_util_list(sol::table const &list, std::string_view what);

// An optional list of hosts, each one util_platform_matches knows: darwin, linux or
// windows, optionally -x86_64 or -arm64. A typo would match no host and say nothing.
std::vector<std::string> sol_util_platforms(sol::object const &obj, std::string_view what);

// Read an optional array-of-strings field; empty when the key is absent. Throws when
// the value isn't a table or a sol_util_list of non-empty strings.
std::vector<std::string> sol_util_get_string_list(sol::table const &table,
                                                  std::string_view key,
                                                  std::string_view context);

// A Lua string argument as is: never a coerced number, never nil. Errors name `fn`.
std::string_view sol_util_string_arg(sol::stack_object arg, std::string_view fn);

// A download's `sha256`, unset when absent. An empty one is an error, never "unverified".
std::optional<std::string> sol_util_get_sha256(sol::table const &table,
                                               std::string_view context);

// Hex BLAKE3 of what `value` is: a table's entries, a function's source lines and what it
// captured, a project file's path by its place under `project_root` and its content. So
// checkouts agree, unless a function reads PROJECT_ROOT or captured a directory in it.
// What a function reads otherwise, from globals or files, is not covered. `files`: those
// whose content counts.
std::string sol_util_fingerprint(sol::object const &value,
                                 std::filesystem::path const &project_root,
                                 std::vector<std::filesystem::path> *files = nullptr);

// Reject every string key `allowed` does not list: a key no parser reads does nothing at
// all, silently. Write `allowed` sorted; the error lists it verbatim.
void sol_util_reject_unknown_keys(sol::table const &table,
                                  std::span<std::string_view const> allowed,
                                  std::string_view context);

}  // namespace envy
