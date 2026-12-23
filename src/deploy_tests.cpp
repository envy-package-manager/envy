#include "deploy.h"

#include "bootstrap.h"
#include "doctest.h"
#include "embedded_init_resources.h"
#include "embedded_shim.h"
#include "engine.h"
#include "manifest.h"
#include "platform.h"
#include "product_shim.h"
#include "util.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

// Every round-trip case below is about a root manifest; '@envy root "false"' opts out of
// the check entirely and gets its own case.
envy::envy_meta root_meta() { return envy::envy_meta{ .root = true }; }

// Read-only fixtures; the same tree manifest_tests walks.
fs::path manifest_fixture_root() {
  auto root{ fs::current_path() / "test_data" / "manifest" };
  if (!fs::exists(root)) {
    root = fs::current_path().parent_path().parent_path() / "test_data" / "manifest";
  }
  return fs::absolute(root);
}

std::string embedded_posix_template() {
  return envy::util_unpack_resource(envy::embedded::kProductScriptPosix);
}

std::string embedded_windows_shim() {
  return envy::util_unpack_resource(envy::embedded::kProductShim);
}

envy::product_info product(std::string name,
                           std::vector<std::string> platforms = {},
                           bool script = true) {
  return { .product_name = std::move(name),
           .value = std::string{ "bin/tool" },
           .provider_canonical = "local.tool@r1",
           .type = envy::pkg_type::CACHE_MANAGED,
           .pkg_path = {},
           .script = script,
           .platforms = std::move(platforms) };
}

// A manifest at `path` whose COMMANDS has each of `names`; no Lua, so no file is read.
struct commands_manifest {
  envy::manifest m;

  explicit commands_manifest(std::vector<std::string> names,
                             fs::path path = "/proj/envy.lua",
                             std::string bin = "tools") {
    m.manifest_path = std::move(path);
    m.meta.bin = std::move(bin);
    m.meta.platforms = "all";
    envy::util_sort(names);  // find_command's order
    for (auto &n : names) {
      m.commands.push_back({ .name = std::move(n),
                             .run = std::vector<std::string>{ "x" },
                             .install = {},
                             .env = {},
                             .cwd = std::nullopt,
                             .platforms = { "linux" } });
    }
  }
};

}  // namespace

TEST_CASE("deploy: bin entries are the products, plus a command's on every platform") {
  commands_manifest const c{ { "fmt", "lint", "tidy" } };
  auto const entries{ envy::deploy_bin_entries({ product("fmt", { "linux" }, false),
                                                 product("tidy", { "windows" }),
                                                 product("cc") },
                                               c.m) };
  REQUIRE(entries.size() == 4);
  // A product sharing a command's name gets the entry everywhere, script or not.
  CHECK(entries[0].product_name == "fmt");
  CHECK(entries[0].script);
  CHECK(entries[0].platforms.empty());
  CHECK(entries[0].provider_canonical == "local.tool@r1");
  CHECK(entries[1].product_name == "tidy");
  CHECK(entries[1].script);
  CHECK(entries[1].platforms.empty());
  CHECK(entries[2].product_name == "cc");  // no command: as it was
  CHECK(entries[2].platforms.empty());
  // A new name: a user-managed entry of no package, whatever the command's platforms.
  CHECK(entries[3].product_name == "lint");
  CHECK(entries[3].script);
  CHECK(entries[3].platforms.empty());
  CHECK(entries[3].provider_canonical.empty());
  CHECK(entries[3].type == envy::pkg_type::USER_MANAGED);
}

TEST_CASE("deploy: a name several platforms' packages provide is one bin entry") {
  commands_manifest const c{ {} };
  auto const entries{ envy::deploy_bin_entries({ product("py", { "darwin" }),
                                                 product("py", { "linux" }, false),
                                                 product("py", { "windows" }),
                                                 product("cc", { "linux" }),
                                                 product("cc"),
                                                 product("ld", {}, false),
                                                 product("ld", { "linux" }) },
                                               c.m) };
  REQUIRE(entries.size() == 3);
  CHECK(entries[0].platforms == std::vector<std::string>{ "darwin", "windows" });
  CHECK(entries[1].platforms.empty());
  CHECK(entries[2].script);
  CHECK(entries[2].platforms == std::vector<std::string>{ "linux" });
}

TEST_CASE("deploy: bin entries differing by case alone are refused") {
  // NTFS and APFS hold one file for both: which runs would depend on the host.
  auto const refused{ [](std::vector<envy::product_info> products,
                         std::vector<std::string> commands,
                         char const *why) {
    commands_manifest const c{ std::move(commands) };
    CAPTURE(why);
    CHECK_THROWS_WITH_AS(envy::deploy_bin_entries(std::move(products), c.m),
                         doctest::Contains(why),
                         std::runtime_error);
  } };
  refused({ product("Tool") },
          { "tool" },
          "product 'Tool' of local.tool@r1 and COMMANDS[\"tool\"] differ only by case");
  refused({},
          { "fmt", "Fmt" },
          "COMMANDS[\"Fmt\"] and COMMANDS[\"fmt\"] differ only by case");
  refused({ product("Tool", { "linux" }), product("tool", { "darwin" }) },
          {},
          "product 'Tool' of local.tool@r1 and product 'tool' of local.tool@r1");
  refused({ product("Tool", { "windows" }) }, { "tool" }, "differ only by case");

  auto const allowed{ [](std::vector<envy::product_info> products,
                         std::vector<std::string> commands,
                         char const *platforms = "all") {
    commands_manifest c{ std::move(commands) };
    c.m.meta.platforms = platforms;
    CHECK_NOTHROW(envy::deploy_bin_entries(std::move(products), c.m));
  } };
  allowed({ product("tool") }, { "tool" });             // a command overrides its product
  allowed({ product("Tool", {}, false) }, { "tool" });  // no file of its own
  allowed({ product("tool"), product("Tool", {}, false) }, {});  // nor this one
  allowed({ product("tool"), product("tool") }, {});  // one name is one file, not two
  allowed({ product("Tool", { "windows" }), product("tool", { "linux" }) }, {});  // .exe
  allowed({ product("Tool", { "windows" }) }, { "tool" }, "posix");  // no Tool.exe
}

TEST_CASE("deploy: a bin entry at the manifest's own path is refused") {
  // '@envy bin "."': a product or command named for the manifest would overwrite it.
  auto const entries{ [](std::vector<std::string> commands,
                         std::vector<envy::product_info> products,
                         std::string bin,
                         fs::path manifest = "/proj/CI.lua") {
    commands_manifest const c{ std::move(commands), std::move(manifest), std::move(bin) };
    return envy::deploy_bin_entries(std::move(products), c.m);
  } };
  CHECK_THROWS_WITH_AS(
      entries({ "ci.lua" }, {}, "."),
      doctest::Contains("COMMANDS[\"ci.lua\"] would overwrite the manifest"),
      std::runtime_error);
  CHECK_THROWS_WITH_AS(
      entries({}, { product("CI.lua") }, "sub/.."),
      doctest::Contains("product 'CI.lua' of local.tool@r1 would overwrite"),
      std::runtime_error);
  CHECK_THROWS_WITH_AS(entries({}, { product("ci") }, "./", "/proj/ci.exe"),  // Windows'
                       doctest::Contains("would overwrite the manifest"),
                       std::runtime_error);
  CHECK_NOTHROW(entries({ "ci.lua" }, { product("ci.lua") }, "tools"));
  CHECK_NOTHROW(entries({}, { product("ci.lua", {}, false) }, "."));
  CHECK_NOTHROW(entries({}, { product("ci.lua", { "windows" }) }, "."));  // ci.lua.exe
}

TEST_CASE("deploy: envy_meta_bin_dir is the bin dir, canonical, only while it exists") {
  auto const root{ manifest_fixture_root() / "repo" };
  auto const bin_dir{ [&](std::optional<std::string> bin) {
    return envy::envy_meta_bin_dir(root, envy::envy_meta{ .bin = std::move(bin) });
  } };
  fs::path const sibling{ fs::canonical(root / "sibling") };
  CHECK(bin_dir("sibling") == sibling);
  CHECK(bin_dir("submodule/../sibling") == sibling);
  CHECK(bin_dir(".") == fs::canonical(root));  // '@envy bin "."'
  CHECK(bin_dir("missing").empty());
  CHECK(bin_dir(std::nullopt).empty());
}

TEST_CASE("deploy: deploy_platforms maps each value and refuses the rest") {
  using envy::platform_id;
  auto const platforms{ [](char const *v) {
    return envy::deploy_platforms(envy::envy_meta{ .platforms = v });
  } };
  CHECK(platforms("posix") == std::vector{ platform_id::POSIX });
  CHECK(platforms("windows") == std::vector{ platform_id::WINDOWS });
  CHECK(platforms("all") == std::vector{ platform_id::POSIX, platform_id::WINDOWS });
  CHECK_THROWS_WITH(platforms("linux"), doctest::Contains("'@envy platforms' must be"));
  CHECK_THROWS_WITH(envy::deploy_platforms(envy::envy_meta{}),
                    doctest::Contains("lacks '@envy platforms'"));
}

TEST_CASE("deploy: kProductScriptVersion is positive") {
  CHECK(envy::kProductScriptVersion > 0);
}

TEST_CASE("deploy: embedded POSIX template has version baked at build time") {
  std::string const tmpl{ embedded_posix_template() };
  std::string const expected_marker{ "schema \"" +
                                     std::to_string(envy::kProductScriptVersion) + "\"" };
  CHECK(tmpl.find(expected_marker) != std::string_view::npos);
  CHECK(tmpl.find("@@ENVY_PRODUCT_SCRIPT_VERSION@@") == std::string_view::npos);
  CHECK(tmpl.find("@@ENVY_VERSION@@") == std::string_view::npos);
  CHECK(tmpl.find("envy-managed") != std::string_view::npos);
  CHECK(tmpl.find("@@PRODUCT_NAME@@") != std::string_view::npos);
}

TEST_CASE("deploy: the Windows shim is a PE image carrying the marker in its DOS header") {
  std::string const shim{ embedded_windows_shim() };
  REQUIRE(shim.size() > 0x40);
  CHECK(shim.starts_with("MZ"));
  CHECK(envy::bootstrap_head_is_envy_managed(shim));
  // The stamp line: schema, then a digest of product_shim.c's text (12 hex), NUL-padded.
  std::string const head{ "\n# envy-managed schema \"" +
                          std::to_string(envy::kProductShimVersion) + "\" source \"" };
  REQUIRE(shim.compare(2, head.size(), head) == 0);
  std::string_view const digest{ std::string_view{ shim }.substr(2 + head.size(), 12) };
  CHECK(std::ranges::all_of(digest, [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  }));
  CHECK(shim.compare(2 + head.size() + 12, 2, "\"\n") == 0);
  CHECK(shim.find_first_not_of('\0', 2 + head.size() + 14) == 0x3C);

  auto const u32{ [&](size_t at) {
    std::uint32_t v{ 0 };
    for (size_t i{ 4 }; i-- > 0;) {
      v = (v << 8) | static_cast<unsigned char>(shim[at + i]);
    }
    return v;
  } };
  size_t const pe{ u32(0x3C) };  // e_lfanew, past the marker line
  REQUIRE(pe + 8 < shim.size());
  CHECK(shim.compare(pe, 4, std::string_view{ "PE\0\0", 4 }) == 0);
  CHECK(u32(pe + 8) == 0);  // COFF TimeDateStamp: every build the same bytes
}

TEST_CASE("deploy: every Windows product is the same shim; its file name is the product") {
  std::string const foo{ envy::deploy_stamp_product_script("foo",
                                                           envy::platform_id::WINDOWS) };
  CHECK(foo == envy::deploy_stamp_product_script("bar", envy::platform_id::WINDOWS));
  CHECK(foo == embedded_windows_shim());
}

TEST_CASE("deploy: stamp_product_script substitutes product name on POSIX") {
  std::string const stamped{ envy::deploy_stamp_product_script("foo",
                                                               envy::platform_id::POSIX) };
  CHECK(stamped.find("foo") != std::string::npos);
  CHECK(stamped.find("@@PRODUCT_NAME@@") == std::string::npos);
  CHECK(stamped.find("envy-managed") != std::string::npos);
  CHECK(stamped.find("schema \"") != std::string::npos);
}

TEST_CASE("deploy: the POSIX script stamps LF; the write applies the newline policy") {
  std::string posix{ envy::deploy_stamp_product_script("foo", envy::platform_id::POSIX) };
  CHECK(posix.find('\n') != std::string::npos);
  envy::util_apply_script_eol(posix, envy::platform_id::POSIX);
  CHECK(posix.find('\r') == std::string::npos);
}

TEST_CASE("deploy: stamp_product_script is deterministic") {
  std::string const a{ envy::deploy_stamp_product_script("foo",
                                                         envy::platform_id::POSIX) };
  std::string const b{ envy::deploy_stamp_product_script("foo",
                                                         envy::platform_id::POSIX) };
  CHECK(a == b);
}

TEST_CASE("deploy: stamp_product_script differs by product name") {
  std::string const foo{ envy::deploy_stamp_product_script("foo",
                                                           envy::platform_id::POSIX) };
  std::string const bar{ envy::deploy_stamp_product_script("bar",
                                                           envy::platform_id::POSIX) };
  CHECK(foo != bar);
  CHECK(foo.find("foo") != std::string::npos);
  CHECK(foo.find("bar") == std::string::npos);
  CHECK(bar.find("bar") != std::string::npos);
  CHECK(bar.find("foo") == std::string::npos);
}

TEST_CASE("deploy: stamp_product_script differs by platform") {
  std::string const posix{ envy::deploy_stamp_product_script("foo",
                                                             envy::platform_id::POSIX) };
  std::string const win{ envy::deploy_stamp_product_script("foo",
                                                           envy::platform_id::WINDOWS) };
  CHECK(posix != win);
  CHECK(posix.find("#!/usr/bin/env bash") != std::string::npos);
  CHECK(win.starts_with("MZ"));
}

TEST_CASE("deploy: bin-dir scripts hand their name to `envy bin`") {
  // The wrapper sets nothing itself: PATH, ENVY_PROJECT_ROOT and the project's ENV all
  // come from envy, so a caller inside another project's activation gets this one's.
  std::string const posix{ envy::deploy_stamp_product_script("foo",
                                                             envy::platform_id::POSIX) };
  CHECK(posix.find("\n. \"${ENVY_SCRIPT%/*}/envy\" bin \"foo\" -- \"$@\"") !=
        std::string::npos);  // sourced: one bash per call
  CHECK(posix.find("export") == std::string::npos);

  // The shim starts envy.bat with its name and command line in the environment
  // (product_shim.h): UTF-16, as the shim's literals are.
  std::string const win{ envy::deploy_stamp_product_script("foo",
                                                           envy::platform_id::WINDOWS) };
  auto const wide{ [](std::string_view s) {
    std::string w;
    for (char c : s) { w += { c, '\0' }; }
    return w;
  } };
  CHECK(win.find(wide(envy::kEnvShim)) != std::string::npos);
  CHECK(win.find(wide(envy::kEnvShimCmdline)) != std::string::npos);
  CHECK(win.find(wide("envy.bat")) != std::string::npos);
}

TEST_CASE("deploy: verify_bin_dir accepts a bin dir under its own manifest") {
  auto const root{ manifest_fixture_root() };
  REQUIRE(fs::exists(root / "repo" / "sibling"));
  CHECK_NOTHROW(envy::deploy_verify_bin_dir(root / "repo" / "sibling",
                                            root / "repo" / "envy.lua",
                                            root_meta()));
}

TEST_CASE("deploy: verify_bin_dir accepts the manifest's own directory as the bin dir") {
  // '@envy bin "."' -- the walk starts on the manifest itself.
  auto const root{ manifest_fixture_root() };
  CHECK_NOTHROW(
      envy::deploy_verify_bin_dir(root / "repo", root / "repo" / "envy.lua", root_meta()));
}

TEST_CASE("deploy: verify_bin_dir rejects a bin dir that resolves another manifest") {
  auto const root{ manifest_fixture_root() };
  CHECK_THROWS_WITH_AS(envy::deploy_verify_bin_dir(root / "repo" / "sibling",
                                                   root / "cache_directive" / "envy.lua",
                                                   root_meta()),
                       doctest::Contains("cache_directive"),
                       std::runtime_error);
}

TEST_CASE("deploy: verify_bin_dir only warns for a manifest discovery cannot see") {
  // '--manifest ci.lua' is a variant build: no bin dir placement can make an upward walk
  // for 'envy.lua' land on it, so refusing would break the workflow outright.
  auto const root{ manifest_fixture_root() };
  CHECK_NOTHROW(envy::deploy_verify_bin_dir(root / "repo" / "sibling",
                                            root / "repo" / "variant.lua",
                                            root_meta()));
}

TEST_CASE("deploy: verify_bin_dir names both manifests in the refusal") {
  auto const root{ manifest_fixture_root() };
  CHECK_THROWS_WITH_AS(envy::deploy_verify_bin_dir(root / "non_git_dir" / "deeply",
                                                   root / "repo" / "envy.lua",
                                                   root_meta()),
                       doctest::Contains("non_git_dir"),
                       std::runtime_error);
}

TEST_CASE("deploy: verify_bin_dir skips the round trip for '@envy root \"false\"'") {
  // The layout that refuses for a root manifest is the declared design for a non-root
  // one: a nested tree deferring to its parent, whose bin dir a superproject checkout
  // still has to be able to restamp in place.
  auto const root{ manifest_fixture_root() };
  envy::envy_meta const non_root{ .root = false };
  CHECK_NOTHROW(envy::deploy_verify_bin_dir(root / "non_git_dir" / "deeply",
                                            root / "repo" / "envy.lua",
                                            non_root));
}
