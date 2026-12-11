#include "deploy.h"

#include "bootstrap.h"
#include "doctest.h"
#include "embedded_init_resources.h"
#include "embedded_shim.h"
#include "platform.h"
#include "product_shim.h"
#include "util.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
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

}  // namespace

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

TEST_CASE("deploy: a shim with the current stamp is current, whatever MSVC built it") {
  std::string const shim{ embedded_windows_shim() };
  REQUIRE(shim.size() > 0x40);
  CHECK(envy::deploy_shim_current(shim, shim));

  std::string other_build{ shim };  // same source and schema, different code bytes
  other_build[0x40] = static_cast<char>(~other_build[0x40]);
  other_build += "padding";
  CHECK(envy::deploy_shim_current(other_build, shim));

  std::string older{ shim };  // another source or schema
  older[0x30] = older[0x30] == 'a' ? 'b' : 'a';
  CHECK_FALSE(envy::deploy_shim_current(older, shim));
  CHECK_FALSE(envy::deploy_shim_current(shim.substr(0, 0x3B), shim));  // truncated
  // Its stamp intact, its body cut short: a checkout or copy that stopped partway.
  CHECK_FALSE(envy::deploy_shim_current(shim.substr(0, shim.size() - 0x100), shim));
  CHECK_FALSE(envy::deploy_shim_current(shim.substr(0, 0x40), shim));
  CHECK_FALSE(envy::deploy_shim_current("", shim));
  CHECK_FALSE(envy::deploy_shim_current("#!/bin/sh\n# envy-managed schema \"8\"\n", shim));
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

TEST_CASE("deploy: product scripts hand the tool to `envy product --run`") {
  // The wrapper sets nothing itself: PATH, ENVY_PROJECT_ROOT and the project's ENV all
  // come from envy, so a caller inside another project's activation gets this one's.
  std::string const posix{ envy::deploy_stamp_product_script("foo",
                                                             envy::platform_id::POSIX) };
  CHECK(posix.find("\n. \"$ENVY_SCRIPT_DIR/envy\" product --run \"foo\" -- \"$@\"") !=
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
