#include "lua_envy_options.h"

#include "lua_envy.h"
#include "semver.h"
#include "sol_util.h"
#include "util.h"

#include <cstdlib>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace envy {
namespace {

struct range_constraint {
  enum class op { ge, gt, le, lt, eq };
  op comparison;
  double value;
};

std::vector<range_constraint> parse_numeric_range(std::string_view range_str) {
  std::vector<range_constraint> constraints;
  std::string_view sv{ range_str };

  while (!sv.empty()) {
    while (!sv.empty() && sv.front() == ' ') { sv.remove_prefix(1); }
    if (sv.empty()) { break; }

    range_constraint::op comparison;
    if (sv.starts_with(">=")) {
      comparison = range_constraint::op::ge;
      sv.remove_prefix(2);
    } else if (sv.starts_with(">")) {
      comparison = range_constraint::op::gt;
      sv.remove_prefix(1);
    } else if (sv.starts_with("<=")) {
      comparison = range_constraint::op::le;
      sv.remove_prefix(2);
    } else if (sv.starts_with("<")) {
      comparison = range_constraint::op::lt;
      sv.remove_prefix(1);
    } else if (sv.starts_with("==")) {
      comparison = range_constraint::op::eq;
      sv.remove_prefix(2);
    } else {
      throw_runtime_error({ "invalid numeric range token near '", sv, "'" });
    }

    while (!sv.empty() && sv.front() == ' ') { sv.remove_prefix(1); }

    // Find end of number token
    auto end{ sv.begin() };
    bool has_dot{ false };
    if (end != sv.end() && (*end == '-' || *end == '+')) { ++end; }
    while (end != sv.end() &&
           ((*end >= '0' && *end <= '9') || (*end == '.' && !has_dot))) {
      if (*end == '.') { has_dot = true; }
      ++end;
    }

    std::string_view num_str{ sv.data(), static_cast<size_t>(end - sv.begin()) };
    if (num_str.empty()) {
      throw_runtime_error({ "invalid numeric range token near '", sv, "'" });
    }

    std::string const num_s{ num_str };
    char *end_ptr{ nullptr };
    double const val{ std::strtod(num_s.c_str(), &end_ptr) };
    if (end_ptr != num_s.c_str() + num_s.size()) {
      throw_runtime_error({ "invalid numeric range token '", num_s, "'" });
    }

    constraints.push_back({ comparison, val });
    sv.remove_prefix(static_cast<size_t>(end - sv.begin()));
  }

  return constraints;
}

bool numeric_constraint_satisfied(range_constraint const &c, double val) {
  switch (c.comparison) {
    case range_constraint::op::ge: return val >= c.value;
    case range_constraint::op::gt: return val > c.value;
    case range_constraint::op::le: return val <= c.value;
    case range_constraint::op::lt: return val < c.value;
    case range_constraint::op::eq: return val == c.value;
  }
  return false;
}

char const *sol_type_display_name(sol::type t) {
  switch (t) {
    case sol::type::string: return "string";
    case sol::type::number: return "number";
    case sol::type::boolean: return "boolean";
    case sol::type::table: return "table";
    case sol::type::lua_nil: return "nil";
    case sol::type::function: return "function";
    case sol::type::userdata: return "userdata";
    case sol::type::thread: return "thread";
    case sol::type::lightuserdata: return "lightuserdata";
    default: return "unknown";
  }
}

void validate_type_constraint(std::string const &ctx,
                              std::string const &type_str,
                              sol::object const &value,
                              std::string const &identity) {
  sol::type const actual{ value.get_type() };

  if (type_str == "string") {
    if (actual != sol::type::string) {
      throw_runtime_error({ ctx,
                            " must be type 'string', got ",
                            sol_type_display_name(actual),
                            " for ",
                            identity });
    }
  } else if (type_str == "boolean") {
    if (actual != sol::type::boolean) {
      throw_runtime_error({ ctx,
                            " must be type 'boolean', got ",
                            sol_type_display_name(actual),
                            " for ",
                            identity });
    }
  } else if (type_str == "int") {
    if (actual != sol::type::number) {
      throw_runtime_error({ ctx,
                            " must be type 'int', got ",
                            sol_type_display_name(actual),
                            " for ",
                            identity });
    }
    lua_State *L{ value.lua_state() };
    int const stack_before{ lua_gettop(L) };
    value.push();
    bool const is_int{ lua_isinteger(L, -1) != 0 };
    lua_settop(L, stack_before);
    if (!is_int) {
      throw_runtime_error({ ctx, " must be type 'int', got float for ", identity });
    }
  } else if (type_str == "float") {
    if (actual != sol::type::number) {
      throw_runtime_error({ ctx,
                            " must be type 'float', got ",
                            sol_type_display_name(actual),
                            " for ",
                            identity });
    }
  } else if (type_str == "table") {
    if (actual != sol::type::table) {
      throw_runtime_error({ ctx,
                            " must be type 'table', got ",
                            sol_type_display_name(actual),
                            " for ",
                            identity });
    }
  } else if (type_str == "list") {
    if (actual != sol::type::table) {
      throw_runtime_error({ ctx,
                            " must be type 'list' (sequential array), got ",
                            sol_type_display_name(actual),
                            " for ",
                            identity });
    }
    sol::table const tbl{ value.as<sol::table>() };
    lua_State *L{ value.lua_state() };
    int const stack_before{ lua_gettop(L) };
    value.push();
    size_t const raw_len{ lua_rawlen(L, -1) };
    lua_settop(L, stack_before);
    size_t count{ 0 };
    for (auto const &kv : tbl) {
      (void)kv;
      ++count;
    }
    if (count != raw_len) {
      throw_runtime_error(
          { ctx,
            " must be type 'list' (sequential array), got non-sequential table for ",
            identity });
    }
  } else if (type_str == "semver") {
    if (actual != sol::type::string) {
      throw_runtime_error({ ctx,
                            " must be type 'semver', got ",
                            sol_type_display_name(actual),
                            " for ",
                            identity });
    }
    std::string const val_str{ value.as<std::string>() };
    nsv_semver_t ver{};
    std::string why;
    if (semver_parse(ver, val_str, &why) != NSV_RET_OK) {
      throw_runtime_error(
          { ctx, " '", val_str, "' is not valid semver for ", identity, why });
    }
  } else {
    throw_runtime_error({ ctx, " has unknown type '", type_str, "' for ", identity });
  }
}

void validate_choices_constraint(std::string const &ctx,
                                 sol::table const &choices,
                                 sol::object const &value,
                                 bool is_list,
                                 std::string const &identity) {
  // Build display string {a, b, c}
  std::ostringstream choices_display;
  choices_display << "{";
  bool first{ true };
  for (auto const &[k, v] : choices) {
    if (!first) { choices_display << ", "; }
    first = false;
    if (v.get_type() == sol::type::string) {
      choices_display << v.as<std::string>();
    } else if (v.get_type() == sol::type::number) {
      choices_display << v.as<double>();
    } else if (v.get_type() == sol::type::boolean) {
      choices_display << (v.as<bool>() ? "true" : "false");
    } else {
      choices_display << "<" << sol_type_display_name(v.get_type()) << ">";
    }
  }
  choices_display << "}";
  std::string const choices_str{ choices_display.str() };

  auto check_one = [&](sol::object const &val,
                       std::string const &val_display,
                       std::string const &element_ctx) {
    for (auto const &[k, choice] : choices) {
      if (val == choice) { return; }
    }
    throw_runtime_error({ element_ctx,
                          " value '",
                          val_display,
                          "' not in ",
                          choices_str,
                          " for ",
                          identity });
  };

  if (is_list) {
    sol::table const tbl{ value.as<sol::table>() };
    int idx{ 0 };
    for (auto const &[k, elem] : tbl) {
      ++idx;
      std::string elem_display;
      if (elem.get_type() == sol::type::string) {
        elem_display = elem.as<std::string>();
      } else if (elem.get_type() == sol::type::number) {
        std::ostringstream oss;
        oss << elem.as<double>();
        elem_display = oss.str();
      } else if (elem.get_type() == sol::type::boolean) {
        elem_display = elem.as<bool>() ? "true" : "false";
      } else {
        elem_display = std::string("<") + sol_type_display_name(elem.get_type()) + ">";
      }

      bool found{ false };
      for (auto const &[ck, choice] : choices) {
        if (elem == choice) {
          found = true;
          break;
        }
      }
      if (!found) {
        throw_runtime_error({ ctx,
                              " element '",
                              elem_display,
                              "' at index ",
                              idx,
                              " not in ",
                              choices_str,
                              " for ",
                              identity });
      }
    }
  } else {
    std::string val_display;
    if (value.get_type() == sol::type::string) {
      val_display = value.as<std::string>();
    } else if (value.get_type() == sol::type::number) {
      std::ostringstream oss;
      oss << value.as<double>();
      val_display = oss.str();
    } else if (value.get_type() == sol::type::boolean) {
      val_display = value.as<bool>() ? "true" : "false";
    } else {
      val_display = std::string("<") + sol_type_display_name(value.get_type()) + ">";
    }
    check_one(value, val_display, ctx);
  }
}

constexpr std::string_view kConstraintKeys[]{ "choices",
                                              "range",
                                              "required",
                                              "type",
                                              "validate" };

// One schema entry, read before any value is: a constraint envy would ignore must fail
// every run, not only the one that sets the option.
struct option_constraint {
  std::optional<sol::table> choices;
  std::optional<std::string> range;
  bool required;
  std::optional<std::string> type;
  std::optional<sol::protected_function> validate;
};

option_constraint parse_constraint(std::string const &key,
                                   sol::table const &entry,
                                   std::string const &identity) {
  std::string const what{ "OPTIONS schema entry '" + key + "' for " + identity };
  sol_util_reject_unknown_keys(entry, kConstraintKeys, what);
  return {
    .choices = sol_util_get_optional<sol::table>(entry, "choices", what),
    .range = sol_util_get_optional<std::string>(entry, "range", what),
    .required = sol_util_get_optional<bool>(entry, "required", what).value_or(false),
    .type = sol_util_get_optional<std::string>(entry, "type", what),
    .validate = sol_util_get_optional<sol::protected_function>(entry, "validate", what),
  };
}

void validate_single_option(std::string const &key,
                            option_constraint const &constraint,
                            sol::object const &value,
                            std::string const &identity) {
  auto const ctx{ "option '" + key + "'" };

  // 1. type check
  bool const has_type{ constraint.type.has_value() };
  std::string const type_str{ constraint.type.value_or("") };
  if (has_type) { validate_type_constraint(ctx, type_str, value, identity); }

  // 2. range check
  if (constraint.range) {
    std::string const &range_str{ *constraint.range };
    if (has_type && type_str == "semver") {
      // The type check already rejected an unparseable value; should one get here, it
      // misses rather than comparing as the zero-initialized 0.0.0.
      std::string const val_str{ value.as<std::string>() };
      nsv_semver_t ver{};
      bool const parsed{ semver_parse(ver, val_str) == NSV_RET_OK };
      std::string why;
      int const match{ semver_range_match(range_str, ver, &why) };
      if (match < 0) {
        throw_runtime_error(
            { ctx, " has invalid range '", range_str, "' for ", identity, why });
      }
      if (!parsed || match == 0) {
        throw_runtime_error({ ctx,
                              " '",
                              val_str,
                              "' does not satisfy range '",
                              range_str,
                              "' for ",
                              identity });
      }
    } else {
      // numeric range
      auto constraints{ parse_numeric_range(range_str) };

      double num_val{ 0.0 };
      if (value.get_type() == sol::type::number) {
        num_val = value.as<double>();
      } else if (value.get_type() == sol::type::string) {
        std::string const val_str{ value.as<std::string>() };
        char *end_ptr{ nullptr };
        num_val = std::strtod(val_str.c_str(), &end_ptr);
        if (val_str.empty() || end_ptr != val_str.c_str() + val_str.size()) {
          throw_runtime_error(
              { ctx, " value '", val_str, "' is not numeric for ", identity });
        }
      } else {
        throw_runtime_error({ ctx, " value is not numeric for ", identity });
      }

      for (auto const &c : constraints) {
        if (!numeric_constraint_satisfied(c, num_val)) {
          std::ostringstream oss;
          oss << ctx << " value " << num_val << " does not satisfy range '" << range_str
              << "' for " << identity;
          throw_runtime_error({ oss.str() });
        }
      }
    }
  }

  // 3. choices check
  if (constraint.choices) {
    validate_choices_constraint(ctx,
                                *constraint.choices,
                                value,
                                type_str == "list",
                                identity);
  }

  // 4. custom validate function
  if (constraint.validate) {
    sol::protected_function_result result{ (*constraint.validate)(value) };
    if (!result.valid()) {
      sol::error err = result;
      throw_runtime_error({ ctx, " validation failed: ", err.what(), " for ", identity });
    }
    sol::object ret{ result };
    sol::type const ret_type{ ret.get_type() };
    switch (ret_type) {
      case sol::type::lua_nil: break;
      case sol::type::boolean:
        if (!ret.as<bool>()) {
          throw_runtime_error({ ctx, " validation failed for ", identity });
        }
        break;
      case sol::type::string:
        throw std::runtime_error(ctx + " validation failed: " + ret.as<std::string>() +
                                 " for " + identity);
      default:
        throw std::runtime_error(ctx + " validate must return nil/true/false/string for " +
                                 identity);
    }
  }
}

}  // namespace

void validate_options_schema(sol::table const &schema,
                             sol::object const &opts,
                             std::string const &identity) {
  // opts should be a table (or nil for empty options)
  sol::table opts_table;
  bool const has_opts{ opts.valid() && opts.get_type() == sol::type::table };
  if (has_opts) { opts_table = opts.as<sol::table>(); }

  // Check each schema entry
  for (auto const &[key_obj, constraint_obj] : schema) {
    if (key_obj.get_type() != sol::type::string) {
      throw_runtime_error(
          { "OPTIONS schema keys must be option names, as in { version = {} }, for ",
            identity });
    }
    std::string const key{ key_obj.as<std::string>() };

    if (constraint_obj.get_type() != sol::type::table) {
      throw_runtime_error(
          { "OPTIONS schema entry for '", key, "' must be a table for ", identity });
    }
    auto const constraint{
      parse_constraint(key, constraint_obj.as<sol::table>(), identity)
    };
    sol::object value{ has_opts ? opts_table[key] : sol::object(sol::lua_nil) };
    bool const present{ value.valid() && value.get_type() != sol::type::lua_nil };

    if (constraint.required && !present) {
      throw_runtime_error({ "option '", key, "' is required for ", identity });
    }

    if (present) { validate_single_option(key, constraint, value, identity); }
  }

  // Reject unknown options
  if (has_opts) {
    for (auto const &[key_obj, _] : opts_table) {
      if (sol::object const entry{ schema.get<sol::object>(key_obj) };
          entry.valid() && entry.get_type() != sol::type::lua_nil) {
        continue;
      }
      lua_State *const L{ key_obj.lua_state() };
      key_obj.push();
      std::string const shown{ luaL_tolstring(L, -1, nullptr) };  // `{ "debug" }` is '1'
      lua_pop(L, 2);

      std::vector<std::string> valid;
      for (auto const &[name, _] : schema) { valid.push_back(name.as<std::string>()); }
      util_sort(valid);
      std::string list;
      for (auto const &name : valid) { list += " " + name; }
      throw_runtime_error(
          { "unknown option '", shown, "' for ", identity, "; valid options:", list });
    }
  }
}

void lua_envy_options_install(sol::table &envy_table) {
  envy_table["options"] = [](sol::this_state ts, sol::object const &schema) {
    if (schema.get_type() != sol::type::table) {
      throw_runtime_error({ "envy.options: schema must be a table, got ",
                            sol_type_display_name(schema.get_type()) });
    }
    sol::state_view lua{ ts };
    sol::object opts{ lua.registry()[ENVY_OPTIONS_RIDX] };

    // Derive identity from globals if available
    std::string identity{ "unknown" };
    sol::object id_obj{ lua.globals()["IDENTITY"] };
    if (id_obj.valid() && id_obj.get_type() == sol::type::string) {
      identity = id_obj.as<std::string>();
    }

    validate_options_schema(schema.as<sol::table>(), opts, identity);
  };
}

}  // namespace envy
