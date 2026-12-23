#include "lua_envy.h"

#include "sol_util.h"

#include "doctest.h"

#include <fstream>
#include <sstream>

namespace envy {

TEST_CASE("envy.EXE_EXT injected into Lua state") {
  auto lua{ sol_util_make_lua_state() };
  lua_envy_install(*lua, {});

  sol::table envy_table = (*lua)["envy"];
  REQUIRE(envy_table.valid());
  sol::object ext_obj = envy_table["EXE_EXT"];
  REQUIRE(ext_obj.is<std::string>());
  std::string const ext{ ext_obj.as<std::string>() };

#if defined(_WIN32)
  CHECK(ext == ".exe");
#else
  CHECK(ext.empty());
#endif
}

TEST_CASE("envy.PROJECT_ROOT is the given root in platform spelling, nil without one") {
  std::filesystem::path const root{ std::filesystem::path{ "/proj" } / "sub" };
  auto with{ sol_util_make_lua_state() };
  lua_envy_install(*with, root);
  sol::object const set{ (*with)["envy"]["PROJECT_ROOT"] };
  REQUIRE(set.is<std::string>());
  CHECK(set.as<std::string>() == std::filesystem::path{ root }.make_preferred().string());

  auto without{ sol_util_make_lua_state() };
  lua_envy_install(*without, {});
  CHECK_FALSE((*without)["envy"]["PROJECT_ROOT"].valid());
}

TEST_CASE("envy.extend is named and keeps its lines") {
  auto lua{ sol_util_make_lua_state() };
  lua_envy_install(*lua, {});
  auto const info{ lua->safe_script(
      "local i = debug.getinfo(envy.extend, 'S'); return i.source, i.linedefined") };
  CHECK(info.get<std::string>(0) == "=envy.extend");
  CHECK(info.get<int>(1) > 0);
}

TEST_CASE("envy.extend") {
  auto lua{ sol_util_make_lua_state() };
  lua_envy_install(*lua, {});

  SUBCASE("extends target with single list") {
    auto result{ lua->safe_script(R"lua(
      local t = {1, 2}
      envy.extend(t, {3, 4})
      return t[1], t[2], t[3], t[4], #t
    )lua") };
    REQUIRE(result.valid());
    CHECK(result.get<int>(0) == 1);
    CHECK(result.get<int>(1) == 2);
    CHECK(result.get<int>(2) == 3);
    CHECK(result.get<int>(3) == 4);
    CHECK(result.get<int>(4) == 4);
  }

  SUBCASE("extends target with multiple lists") {
    auto result{ lua->safe_script(R"lua(
      local t = {"a"}
      envy.extend(t, {"b", "c"}, {"d"})
      return t[1], t[2], t[3], t[4], #t
    )lua") };
    REQUIRE(result.valid());
    CHECK(result.get<std::string>(0) == "a");
    CHECK(result.get<std::string>(1) == "b");
    CHECK(result.get<std::string>(2) == "c");
    CHECK(result.get<std::string>(3) == "d");
    CHECK(result.get<int>(4) == 4);
  }

  SUBCASE("handles empty source lists") {
    auto result{ lua->safe_script(R"lua(
      local t = {1}
      envy.extend(t, {}, {2}, {})
      return t[1], t[2], #t
    )lua") };
    REQUIRE(result.valid());
    CHECK(result.get<int>(0) == 1);
    CHECK(result.get<int>(1) == 2);
    CHECK(result.get<int>(2) == 2);
  }

  SUBCASE("handles empty target") {
    auto result{ lua->safe_script(R"lua(
      local t = {}
      envy.extend(t, {1, 2, 3})
      return t[1], t[2], t[3], #t
    )lua") };
    REQUIRE(result.valid());
    CHECK(result.get<int>(0) == 1);
    CHECK(result.get<int>(1) == 2);
    CHECK(result.get<int>(2) == 3);
    CHECK(result.get<int>(3) == 3);
  }

  SUBCASE("returns target table") {
    auto result{ lua->safe_script(R"lua(
      local t = {1}
      local r = envy.extend(t, {2})
      return t == r
    )lua") };
    REQUIRE(result.valid());
    CHECK(result.get<bool>(0) == true);
  }

  SUBCASE("works with no additional arguments") {
    auto result{ lua->safe_script(R"lua(
      local t = {1, 2, 3}
      envy.extend(t)
      return #t
    )lua") };
    REQUIRE(result.valid());
    CHECK(result.get<int>(0) == 3);
  }

  SUBCASE("errors on non-table first argument") {
    auto result{ lua->safe_script(R"lua(
      local ok, err = pcall(function() envy.extend("not a table", {1}) end)
      return ok, err:match("first argument must be a table") ~= nil
    )lua") };
    REQUIRE(result.valid());
    CHECK(result.get<bool>(0) == false);
    CHECK(result.get<bool>(1) == true);
  }

  SUBCASE("errors on non-table additional argument") {
    auto result{ lua->safe_script(R"lua(
      local ok, err = pcall(function() envy.extend({}, {1}, "bad", {2}) end)
      return ok, err:match("argument 3 must be a table") ~= nil
    )lua") };
    REQUIRE(result.valid());
    CHECK(result.get<bool>(0) == false);
    CHECK(result.get<bool>(1) == true);
  }

  SUBCASE("refuses a list whose tail a nil hole would drop") {
    auto result{ lua->safe_script(R"lua(
      local t = {1}
      local holed, err = pcall(function() envy.extend(t, {2, nil, 3}) end)
      local named, why = pcall(function() envy.extend(t, {2}, {3, extra = 4}) end)
      return holed, tostring(err), named, tostring(why), #envy.extend({}, {1, nil, nil})
    )lua") };
    REQUIRE(result.valid());
    CHECK_FALSE(result.get<bool>(0));
    CHECK(result.get<std::string>(1).find("argument 2 must not have holes: [2] is nil") !=
          std::string::npos);
    CHECK_FALSE(result.get<bool>(2));
    CHECK(result.get<std::string>(3).find("argument 3") != std::string::npos);
    CHECK(result.get<int>(4) == 1);  // trailing nils leave a plain list
  }

  SUBCASE("preserves non-array keys in target") {
    auto result{ lua->safe_script(R"lua(
      local t = {1, 2, name = "test"}
      envy.extend(t, {3})
      return t[1], t[2], t[3], t.name, #t
    )lua") };
    REQUIRE(result.valid());
    CHECK(result.get<int>(0) == 1);
    CHECK(result.get<int>(1) == 2);
    CHECK(result.get<int>(2) == 3);
    CHECK(result.get<std::string>(3) == "test");
    CHECK(result.get<int>(4) == 3);
  }
}

// The chunk name envy.loadenv anchors on; only its directory has to exist.
constexpr char kCaller[]{ "@test_data/lua/caller.lua" };

TEST_CASE("envy.loadenv hands back what the module returns") {
  auto lua{ sol_util_make_lua_state() };
  lua_envy_install(*lua, {});

  SUBCASE("a returned table is the result") {
    auto const result{ lua->safe_script(R"lua(
      local m = envy.loadenv("loadenv.mod_table")
      return m.NAME, m.greet()
    )lua",
                                        sol::script_pass_on_error,
                                        kCaller) };
    REQUIRE(result.valid());
    CHECK(result.get<std::string>(0) == "table-mod");
    CHECK(result.get<std::string>(1) == "hi");
  }

  SUBCASE("a module that returns nothing still hands back its globals") {
    auto const result{ lua->safe_script(R"lua(
      local m = envy.loadenv("loadenv.mod_globals")
      return m.NAME, m.greet()
    )lua",
                                        sol::script_pass_on_error,
                                        kCaller) };
    REQUIRE(result.valid());
    CHECK(result.get<std::string>(0) == "globals-mod");
    CHECK(result.get<std::string>(1) == "hello");
  }

  SUBCASE("an absolute module path cannot leave the caller's directory") {
    // `dir / subpath` adopts an absolute subpath whole, dropping dir entirely.
    auto const result{ lua->safe_script(R"lua(
      local ok, err = pcall(function() return envy.loadenv("/tmp/helper") end)
      return ok, err
    )lua",
                                        sol::script_pass_on_error,
                                        kCaller) };
    REQUIRE(result.valid());
    CHECK(result.get<bool>(0) == false);
    CHECK(result.get<std::string>(1).find("resolves outside") != std::string::npos);
  }

  SUBCASE("a non-table return value is an error naming the module") {
    auto const result{ lua->safe_script(R"lua(
      local ok, err = pcall(function() return envy.loadenv("loadenv.mod_number") end)
      return ok, err
    )lua",
                                        sol::script_pass_on_error,
                                        kCaller) };
    REQUIRE(result.valid());
    CHECK(result.get<bool>(0) == false);
    CHECK(result.get<std::string>(1).find("loadenv.mod_number") != std::string::npos);
  }
}

TEST_CASE("envy.loadenv leaves ENVY_BUNDLE nil: no bundle is involved") {
  auto lua{ sol_util_make_lua_state() };
  lua_envy_install(*lua, {});

  auto const result{ lua->safe_script(R"lua(
    return envy.loadenv("loadenv.mod_bundle").FROM_BUNDLE
  )lua",
                                      sol::script_pass_on_error,
                                      kCaller) };
  REQUIRE(result.valid());
  CHECK(result.get<bool>(0) == false);
}

TEST_CASE("envy.loadenv_bundle points a spec at envy.loadenv_spec") {
  // Installed as a refusal everywhere but a manifest, so a spec gets a sentence.
  auto lua{ sol_util_make_lua_state() };
  lua_envy_install(*lua, {});

  auto const result{ lua->safe_script(R"lua(
    local ok, err = pcall(function() envy.loadenv_bundle("tools", "lib.entries") end)
    return ok, err
  )lua",
                                      sol::script_pass_on_error) };
  REQUIRE(result.valid());
  CHECK(result.get<bool>(0) == false);
  CHECK(result.get<std::string>(1).find("envy.loadenv_spec") != std::string::npos);
}

TEST_CASE("every envy function is declared in the LuaLS type definitions") {
  // src/resources/envy.lua is what `envy init` hands an editor. Nothing else compares
  // it against the runtime, so a new envy.* used to reach users as an undefined global.
  auto lua{ sol_util_make_lua_state() };
  lua_envy_install(*lua, {});

  std::ifstream types{ "src/resources/envy.lua" };
  REQUIRE(types.good());
  std::stringstream buf;
  buf << types.rdbuf();
  std::string const declarations{ buf.str() };

  sol::table const envy_table = (*lua)["envy"];
  for (auto const &[key, value] : envy_table) {
    if (!key.is<std::string>() || value.get_type() != sol::type::function) { continue; }
    std::string const decl{ "function envy." + key.as<std::string>() + "(" };
    CHECK_MESSAGE(declarations.find(decl) != std::string::npos,
                  "undeclared in src/resources/envy.lua: ",
                  key.as<std::string>());
  }
}

}  // namespace envy
