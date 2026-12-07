#include "deploy.h"

#include "doctest.h"
#include "embedded_init_resources.h"
#include "platform.h"
#include "util.h"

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

std::string embedded_windows_template() {
  return envy::util_unpack_resource(envy::embedded::kProductScriptWindows);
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

TEST_CASE("deploy: embedded Windows template has version baked at build time") {
  std::string const tmpl{ embedded_windows_template() };
  std::string const expected_marker{ "schema \"" +
                                     std::to_string(envy::kProductScriptVersion) + "\"" };
  CHECK(tmpl.find(expected_marker) != std::string_view::npos);
  CHECK(tmpl.find("@@ENVY_PRODUCT_SCRIPT_VERSION@@") == std::string_view::npos);
  CHECK(tmpl.find("@@ENVY_VERSION@@") == std::string_view::npos);
  CHECK(tmpl.find("envy-managed") != std::string_view::npos);
  CHECK(tmpl.find("@@PRODUCT_NAME@@") != std::string_view::npos);
}

TEST_CASE("deploy: stamp_product_script substitutes product name on POSIX") {
  std::string const stamped{ envy::deploy_stamp_product_script("foo",
                                                               envy::platform_id::POSIX) };
  CHECK(stamped.find("foo") != std::string::npos);
  CHECK(stamped.find("@@PRODUCT_NAME@@") == std::string::npos);
  CHECK(stamped.find("envy-managed") != std::string::npos);
  CHECK(stamped.find("schema \"") != std::string::npos);
}

TEST_CASE("deploy: stamp_product_script substitutes product name on Windows") {
  std::string const stamped{
    envy::deploy_stamp_product_script("foo", envy::platform_id::WINDOWS)
  };
  CHECK(stamped.find("foo") != std::string::npos);
  CHECK(stamped.find("@@PRODUCT_NAME@@") == std::string::npos);
  CHECK(stamped.find("envy-managed") != std::string::npos);
  CHECK(stamped.find("schema \"") != std::string::npos);
}

TEST_CASE("deploy: stamps LF for both targets; the policy is what makes .bat CRLF") {
  // The stamper stays template-focused: util_write_script applies the newline policy, so
  // it is the single point a future script writer cannot bypass. What the writer produces
  // for a .bat is checked end to end in functional_tests -- here, only the composition.
  std::string win{ envy::deploy_stamp_product_script("foo", envy::platform_id::WINDOWS) };
  CHECK(win.find('\n') != std::string::npos);
  CHECK(win.find('\r') == std::string::npos);

  envy::util_apply_script_eol(win, envy::platform_id::WINDOWS);
  for (size_t i{ 0 }; i < win.size(); ++i) {
    if (win[i] == '\n') {
      CHECK(i > 0);
      CHECK(win[i - 1] == '\r');
    }
    if (win[i] == '\r') {
      CHECK(i + 1 < win.size());
      CHECK(win[i + 1] == '\n');
    }
  }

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
  CHECK(win.find("@echo off") != std::string::npos);
}

TEST_CASE("deploy: product scripts hand the tool to `envy product --run`") {
  // The wrapper sets nothing itself: PATH, ENVY_PROJECT_ROOT and the project's ENV all
  // come from envy, so a caller inside another project's activation gets this one's.
  std::string const posix{ envy::deploy_stamp_product_script("foo",
                                                             envy::platform_id::POSIX) };
  CHECK(posix.find("\n. \"$ENVY_SCRIPT_DIR/envy\" product --run \"foo\" -- \"$@\"") !=
        std::string::npos);  // sourced: one bash per call
  CHECK(posix.find("export") == std::string::npos);

  std::string const win{ envy::deploy_stamp_product_script("foo",
                                                           envy::platform_id::WINDOWS) };
  CHECK(win.find("\n\"%~dp0envy.bat\" product --run \"foo\" -- %*") != std::string::npos);
  CHECK(win.find("call ") == std::string::npos);  // call doubles carets in arguments
  CHECK(win.find("set \"") == std::string::npos);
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
