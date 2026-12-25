#include "manifest.h"

#include "test_env_scope.h"
#include "util.h"

#include "sol/sol.hpp"

#include "doctest.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

namespace fs = std::filesystem;

fs::path test_data_root() {
  auto root{ fs::current_path() / "test_data" / "manifest" };
  if (!fs::exists(root)) {
    root = fs::current_path().parent_path().parent_path() / "test_data" / "manifest";
  }
  return fs::absolute(root);
}

}  // namespace

TEST_CASE("manifest::discover finds envy.lua in current directory") {
  auto test_root{ test_data_root() };
  auto repo_root{ test_root / "repo" };
  REQUIRE(fs::exists(repo_root / "envy.lua"));

  auto result{ envy::manifest::discover(false, repo_root) };

  REQUIRE(result.has_value());
  CHECK(result->path.filename() == "envy.lua");
  CHECK(result->path.parent_path() == repo_root);
}

TEST_CASE("manifest::discover searches upward from subdirectory") {
  auto test_root{ test_data_root() };
  auto nested{ test_root / "repo" / "sibling" };
  REQUIRE(fs::exists(nested));

  auto result{ envy::manifest::discover(false, nested) };

  REQUIRE(result.has_value());
  CHECK(result->path.filename() == "envy.lua");
  CHECK(result->path.parent_path() == test_root / "repo");
}

TEST_CASE("manifest::discover traverses through submodule (.git file)") {
  auto test_root{ test_data_root() };
  auto submodule_nested{ test_root / "repo" / "submodule" / "nested" };
  REQUIRE(fs::exists(submodule_nested));

  // Verify .git is a file (submodule), not directory
  auto git_file{ test_root / "repo" / "submodule" / ".git" };
  if (!fs::exists(git_file)) {
    // Fixture absent on this platform; create a placeholder .git file to emulate submodule
    // boundary.
    std::ofstream f{ git_file };
    f << "gitdir: ../.git/modules/submodule";
  }
  REQUIRE(fs::exists(git_file));
  REQUIRE(fs::is_regular_file(git_file));

  auto result{ envy::manifest::discover(false, submodule_nested) };

  REQUIRE(result.has_value());
  CHECK(result->path.filename() == "envy.lua");
  CHECK(result->path.parent_path() == test_root / "repo");

  // Leave placeholder in place for subsequent test runs; fixture removal unnecessary.
}

TEST_CASE("manifest::discover stops at .git directory boundary") {
  // Create a temporary repo structure without envy.lua
  auto temp_root{ fs::temp_directory_path() / "envy-test-git-boundary" };
  fs::create_directories(temp_root / "test_repo" / ".git");
  fs::create_directories(temp_root / "test_repo" / "subdir");

  auto result{ envy::manifest::discover(false, temp_root / "test_repo" / "subdir") };
  // Should stop at .git directory, not find anything
  CHECK_FALSE(result.has_value());

  fs::remove_all(temp_root);
}

TEST_CASE("manifest::discover finds envy.lua in non-git directory") {
  auto test_root{ test_data_root() };
  auto non_git{ test_root / "non_git_dir" };
  REQUIRE(fs::exists(non_git / "envy.lua"));

  auto result{ envy::manifest::discover(false, non_git) };

  REQUIRE(result.has_value());
  CHECK(result->path.filename() == "envy.lua");
  CHECK(result->path.parent_path() == non_git);
}

TEST_CASE("manifest::discover searches upward in non-git directory") {
  auto test_root{ test_data_root() };
  auto deeply_nested{ test_root / "non_git_dir" / "deeply" / "nested" / "path" };
  REQUIRE(fs::exists(deeply_nested));

  auto result{ envy::manifest::discover(false, deeply_nested) };

  REQUIRE(result.has_value());
  CHECK(result->path.filename() == "envy.lua");
  CHECK(result->path.parent_path() == test_root / "non_git_dir");
}

TEST_CASE("manifest::discover returns nullopt when no envy.lua found") {
  // Use a system temp directory that's guaranteed to not have envy.lua
  auto temp_root{ fs::temp_directory_path() / "envy-test-no-manifest" };
  fs::create_directories(temp_root);

  auto result{ envy::manifest::discover(false, temp_root) };
  CHECK_FALSE(result.has_value());

  fs::remove_all(temp_root);
}

TEST_CASE("manifest::discovery_start_dir resolves a relative anchor") {
  // discover() walks up with parent_path() and stops once it stops changing, which a
  // relative anchor reaches at its own first segment -- above the tree it named.
  auto const relative{ fs::relative(test_data_root() / "repo", fs::current_path()) };
  REQUIRE(relative.is_relative());

  auto const start{ envy::manifest::discovery_start_dir(relative) };
  CHECK(start.is_absolute());

  auto const result{ envy::manifest::discover(false, start) };
  REQUIRE(result.has_value());
  CHECK(result->path == fs::weakly_canonical(test_data_root() / "repo" / "envy.lua"));
}

TEST_CASE("manifest::find_manifest_path anchors discovery on the from directory") {
  auto const nested{ test_data_root() / "repo" / "sibling" };
  REQUIRE(fs::exists(nested));

  auto const found{ envy::manifest::find_manifest_path(std::nullopt, false, nested) };
  CHECK(found == fs::weakly_canonical(test_data_root() / "repo" / "envy.lua"));
}

TEST_CASE("manifest::find_manifest_path anchors nearest mode on the same directory") {
  // nearest and root mode differ only under '@envy root "false"'; both have to start
  // where the anchor says, or --subproject and --project disagree about "here".
  auto const nested{ test_data_root() / "non_git_dir" / "deeply" / "nested" / "path" };
  REQUIRE(fs::exists(nested));

  auto const found{ envy::manifest::find_manifest_path(std::nullopt, true, nested) };
  CHECK(found == fs::weakly_canonical(test_data_root() / "non_git_dir" / "envy.lua"));
}

TEST_CASE("manifest::find_manifest_path walks through a submodule's .git file") {
  // The boundary is a .git *directory*; a bin dir inside a submodule still resolves the
  // superproject that deployed it, which is what deploy_verify_bin_dir relies on.
  auto const nested{ test_data_root() / "repo" / "submodule" / "nested" };
  REQUIRE(fs::exists(nested));

  auto const found{ envy::manifest::find_manifest_path(std::nullopt, false, nested) };
  CHECK(found == fs::weakly_canonical(test_data_root() / "repo" / "envy.lua"));
}

TEST_CASE("manifest::find_manifest_path prefers an explicit manifest over the anchor") {
  auto const explicit_path{ test_data_root() / "cache_directive" / "envy.lua" };
  REQUIRE(fs::exists(explicit_path));

  auto const found{
    envy::manifest::find_manifest_path(explicit_path, false, test_data_root() / "repo")
  };
  CHECK(found == fs::absolute(explicit_path));
}

TEST_CASE("manifest::discover carries the manifest's bytes and directives") {
  auto const test_root{ test_data_root() };

  auto const result{ envy::manifest::discover(false, test_root / "cache_directive") };

  REQUIRE(result.has_value());
  REQUIRE(result->meta.version.has_value());
  CHECK(*result->meta.version == "1.2.3");
  REQUIRE(result->meta.cache_local.has_value());
  CHECK(*result->meta.cache_local == "relcache");
  // The bytes come back with the directives, so loading them into Lua costs no second
  // read.
  CHECK(result->content == envy::util_load_file(result->path));
}

// parse_envy_meta stop-at-code tests --------------------------

TEST_CASE("parse_envy_meta ignores directives below the manifest's first code line") {
  auto const meta{ envy::parse_envy_meta(R"(-- @envy version "1.2.3"
PACKAGES = {}
-- @envy cache-local "too-late"
-- @envy cache-mode "local"
)") };

  REQUIRE(meta.version.has_value());
  CHECK(*meta.version == "1.2.3");
  // Below the first code line these are not directives at all -- which is also why the
  // removed cache-posix/cache-win keys down there do not throw.
  CHECK_FALSE(meta.cache_local.has_value());
  CHECK_FALSE(meta.declared_cache_mode.has_value());
}

// The six cases below fix where the header ends. Each has a twin in
// functional_tests/test_bootstrap.py driving the launcher scripts over the same bytes: the
// launchers resolve a version and a mirror before this parser ever runs, so a rule that
// holds in only one of them downloads one release and execs a binary that wanted another.

TEST_CASE("parse_envy_meta reads past a tab-indented comment") {
  // Tabs and spaces indent a header line alike. Worth its own case because cmd.exe's
  // `for /f` strips only the delimiters it is given: envy.bat naming space alone left the
  // tab in the first token, so a tab-indented comment ended its header two lines early.
  auto const meta{ envy::parse_envy_meta(
      "\t-- a tab-indented comment\n"
      "\t-- @envy bin \"tools\"\n"
      "-- @envy version \"3.2.1\"\n"
      "PACKAGES = {}\n") };

  REQUIRE(meta.version.has_value());
  CHECK(*meta.version == "3.2.1");
  REQUIRE(meta.bin.has_value());
  CHECK(*meta.bin == "tools");
}

TEST_CASE("parse_envy_meta rejects a repeated directive") {
  // The launchers took any `root "false"`, envy and the hooks the last (#448). A repeat
  // is an error, so no reader has a rule to pick.
  CHECK_THROWS_WITH_AS(envy::parse_envy_meta("-- @envy bin \"old\"\n"
                                             "-- @envy bin \"new\"\n"
                                             "PACKAGES = {}\n"),
                       doctest::Contains("'@envy bin' appears twice"),
                       std::runtime_error);
  CHECK_THROWS_AS(
      envy::parse_envy_meta("-- @envy root \"true\"\n-- @envy root \"false\"\n"),
      std::runtime_error);
}

// The canonical directive (docs/envy-init.md) is the one every reader parses alike. Any
// other comment starting `@envy` is an error: a launcher might read a form envy skipped.
TEST_CASE("parse_envy_meta rejects a comment starting @envy that is not a directive") {
  for (char const *line : { "--@envy version \"1.2.3\"",     // bat reads no such line
                            "-- @envy version\"1.2.3\"",     // nor this
                            "-- @envy version 1.2.3",        // unquoted
                            "-- @envy version \"1.2.3",      // unclosed
                            "-- @envy Version \"1.2.3\"",    // hooks match keys exactly
                            "-- @envy cache_local \"out\"",  // '_' is not a key byte
                            "-- @envy",
                            "-- @envyish \"x\"" }) {
    CAPTURE(line);
    CHECK_THROWS_WITH_AS(envy::parse_envy_meta(std::string{ line } + "\nPACKAGES = {}\n"),
                         doctest::Contains("malformed '@envy' directive"),
                         std::runtime_error);
  }
  // Not starting `@envy`, so plain comments: LuaLS annotations and prose.
  CHECK_NOTHROW(envy::parse_envy_meta("---@envy version \"1.2.3\"\n-- see @envy docs\n"));
}

TEST_CASE("parse_envy_meta rejects a value the readers would see differently") {
  // Padding: bash trimmed it. Empty: launchers read unset. Non-ASCII: envy.bat reads the
  // console codepage. '!': delayed expansion eats it.
  for (char const *value : { " 1.2.3",
                             "1.2.3 ",
                             "\t1.2.3",
                             "",
                             "out/caf\xc3\xa9",
                             "out/a!b",
                             "out/a\tb",
                             "out/a\x7f" }) {
    CAPTURE(value);
    CHECK_THROWS_WITH_AS(
        envy::parse_envy_meta(std::string{ "-- @envy cache-local \"" } + value + "\"\n"),
        doctest::Contains("malformed '@envy' directive"),
        std::runtime_error);
  }
}

TEST_CASE("envy_directive_value_problem: what init and use may stamp or fetch from") {
  for (char const *ok : { "https://h:8443/a-b_c.d~e%20f?x=1&y=2",
                          "s3://b/r",
                          "file://C:\\mirrors\\envy",
                          "tools/x" }) {
    CAPTURE(ok);
    CHECK(envy::envy_directive_value_problem(ok) == nullptr);
  }
  // `tools"x` reads back as `tools`; a newline would stamp a second directive.
  using sv = std::string_view;
  for (sv bad : { sv{ "tools\"x" },
                  sv{ "https://x\n-- @envy version" },
                  sv{ "a\rb" },
                  sv{ "a\tb" },
                  sv{ "a!b" },
                  sv{},
                  sv{ "a\0b", 3 } }) {
    CAPTURE(bad);
    CHECK(envy::envy_directive_value_problem(bad) != nullptr);
  }
}

TEST_CASE("parse_envy_meta takes a value verbatim up to the next quote") {
  // No escapes: `\` is a byte like any other, and the value ends at the first `"`.
  auto const meta{ envy::parse_envy_meta(
      "-- @envy state-dir \"out\\state\"\n"
      "-- @envy mirror \"file://C:\\a\\\\b\"  -- trailing words are ignored\n") };

  REQUIRE(meta.state_dir.has_value());
  CHECK(*meta.state_dir == "out\\state");
  REQUIRE(meta.mirror.has_value());
  CHECK(*meta.mirror == "file://C:\\a\\\\b");
}

TEST_CASE("parse_envy_meta rejects a version that is not MAJOR.MINOR.PATCH") {
  // The launchers download any pinned string; `1.2.3/../x` reached outside envy/ (#448).
  for (char const *v : { "1.2", "1.2.3.4", "1.2.3-rc.1", "v1.2.3", "1.2.3/../9.9.9" }) {
    CAPTURE(v);
    CHECK_THROWS_WITH_AS(
        envy::parse_envy_meta(std::string{ "-- @envy version \"" } + v + "\"\n"),
        doctest::Contains("'@envy version' must be MAJOR.MINOR.PATCH"),
        std::runtime_error);
  }
  CHECK(envy::parse_envy_meta("-- @envy version \"0.10.0\"\n").version == "0.10.0");
}

TEST_CASE("parse_envy_meta ends the header at a semicolon-led line") {
  // Lua's empty statement is a line of code like any other. Worth its own case because
  // cmd.exe's `for /f` reads `;` as a comment marker by default and skipped such a line
  // instead of stopping on it, so envy.bat took the directive underneath; it now passes
  // `eol=` to clear the marker.
  auto const meta{ envy::parse_envy_meta(
      "-- @envy version \"1.2.3\"\n"
      ";PACKAGES = {}\n"
      "-- @envy version \"9.9.9\"\n") };

  REQUIRE(meta.version.has_value());
  CHECK(*meta.version == "1.2.3");
}

TEST_CASE("parse_envy_meta ends the header at a block comment's continuation line") {
  // `  still inside it ]]` starts no `--`, so the scan treats it as code. A reader that
  // tracked Lua block-comment nesting instead would take the directive below it.
  auto const meta{ envy::parse_envy_meta(R"(--[[ a block comment
  still inside it ]]
-- @envy version "9.9.9"
)") };

  CHECK_FALSE(meta.version.has_value());
}

TEST_CASE("parse_envy_meta reads a directive inside a block comment") {
  // Inside the block the line does start with `--`, so it parses. Pinned as the deliberate
  // consequence of matching on the comment marker alone, not endorsed as a way to write
  // one.
  auto const meta{ envy::parse_envy_meta(R"(--[[
-- @envy version "7.6.5"
]]
PACKAGES = {}
)") };

  REQUIRE(meta.version.has_value());
  CHECK(*meta.version == "7.6.5");
}

TEST_CASE("parse_envy_meta reads a CRLF manifest") {
  // A blank line is `\r` alone, which the stop-at-code test counts as whitespace, and a
  // value ends at its closing quote -- so no carriage return reaches a download URL.
  auto const meta{ envy::parse_envy_meta(
      "-- @envy version \"5.4.3\"\r\n\r\n-- @envy bin \"tools\"\r\nPACKAGES = {}\r\n") };

  REQUIRE(meta.version.has_value());
  CHECK(*meta.version == "5.4.3");
  REQUIRE(meta.bin.has_value());
  CHECK(*meta.bin == "tools");
}

TEST_CASE("parse_envy_meta reads a header that runs to end of file") {
  // No code line to stop at, and no trailing newline either.
  auto const meta{ envy::parse_envy_meta("-- @envy version \"6.5.4\"") };

  REQUIRE(meta.version.has_value());
  CHECK(*meta.version == "6.5.4");
}

TEST_CASE("parse_envy_meta reads the whole header past blanks and plain comments") {
  auto const meta{ envy::parse_envy_meta(R"(-- a plain comment

  -- @envy version "9.9.9"

-- another comment
   -- @envy bin "tools"
PACKAGES = {}
)") };

  REQUIRE(meta.version.has_value());
  CHECK(*meta.version == "9.9.9");
  REQUIRE(meta.bin.has_value());
  CHECK(*meta.bin == "tools");
}

// find_envy_directive shares the walk above, so these cases pin only what the span adds:
// which line a rewriter lands on, and where the value's bytes sit within it.

TEST_CASE("find_envy_directive spans the value inside the quotes") {
  std::string_view const content{ "-- @envy version \"1.2.3\"\nPACKAGES = {}\n" };

  auto const span{ envy::find_envy_directive(content, "version") };

  REQUIRE(span.has_value());
  CHECK(content.substr(span->value_begin, span->value_end - span->value_begin) == "1.2.3");
  CHECK(content.substr(span->line_begin, span->line_end - span->line_begin) ==
        "-- @envy version \"1.2.3\"");
}

TEST_CASE("find_envy_directive keeps a CRLF's carriage return out of the value span") {
  std::string_view const content{ "-- @envy version \"5.4.3\"\r\nPACKAGES = {}\r\n" };

  auto const span{ envy::find_envy_directive(content, "version") };

  REQUIRE(span.has_value());
  CHECK(content.substr(span->value_begin, span->value_end - span->value_begin) == "5.4.3");
  // The line span does hold the '\r': it ends at the '\n', which is what lets a whole-line
  // delete take both bytes and an insert land after them.
  CHECK(content[span->line_end - 1] == '\r');
  CHECK(content[span->line_end] == '\n');
}

TEST_CASE("find_envy_directive ignores directives below the first code line") {
  auto const span{ envy::find_envy_directive("PACKAGES = {}\n-- @envy bin \"tools\"\n",
                                             "bin") };

  CHECK_FALSE(span.has_value());
}

TEST_CASE("find_envy_directive spans a header that runs to end of file") {
  std::string_view const content{ "-- @envy version \"6.5.4\"" };

  auto const span{ envy::find_envy_directive(content, "version") };

  REQUIRE(span.has_value());
  CHECK(span->line_end == content.size());
  CHECK(content.substr(span->value_begin, span->value_end - span->value_begin) == "6.5.4");
}

TEST_CASE("find_envy_directive returns nullopt for an absent key") {
  CHECK_FALSE(
      envy::find_envy_directive("-- @envy version \"1.0\"\n", "sha256sums").has_value());
}

// load tests -------------------------------------------------

TEST_CASE("manifest::load parses simple string package") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = { { spec = "arm.gcc@v2", source = "/fake/r.lua" } }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->identity == "arm.gcc@v2");
  CHECK(m->packages[0]->is_local());
  CHECK(m->packages[0]->serialized_options == "{}");
}

TEST_CASE("manifest::load parses multiple string packages") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "arm.gcc@v2", source = "/fake/r.lua" },
      { spec = "gnu.binutils@v3", source = "/fake/r.lua" },
      { spec = "vendor.openocd@v1", source = "/fake/r.lua" }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 3);
  CHECK(m->packages[0]->identity == "arm.gcc@v2");
  CHECK(m->packages[1]->identity == "gnu.binutils@v3");
  CHECK(m->packages[2]->identity == "vendor.openocd@v1");
}

TEST_CASE("manifest::load parses table package with remote source") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      {
        spec = "arm.gcc@v2",
        source = "https://example.com/gcc.lua",
        sha256 = "abc123"
      }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->identity == "arm.gcc@v2");

  auto const *remote{ std::get_if<envy::pkg_cfg::remote_source>(&m->packages[0]->source) };
  REQUIRE(remote != nullptr);
  CHECK(remote->url == "https://example.com/gcc.lua");
  CHECK(remote->sha256 == "abc123");
}

TEST_CASE("manifest::load parses table package with local source") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      {
        spec = "local.wrapper@v1",
        source = "./specs/wrapper.lua"
      }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/project/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->identity == "local.wrapper@v1");

  auto const *local{ std::get_if<envy::pkg_cfg::local_source>(&m->packages[0]->source) };
  REQUIRE(local != nullptr);
  CHECK(local->file_path == fs::path("/project/specs/wrapper.lua"));
}

TEST_CASE("manifest::load parses table package with options") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      {
        spec = "arm.gcc@v2", source = "/fake/r.lua",
        options = {
          version = "13.2.0",
          target = "arm-none-eabi"
        }
      }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->identity == "arm.gcc@v2");

  // Deserialize and check
  sol::state lua;
  auto opts_result{ lua.safe_script("return " + m->packages[0]->serialized_options) };
  REQUIRE(opts_result.valid());
  sol::table opts = opts_result;
  CHECK(sol::object(opts["version"]).as<std::string>() == "13.2.0");
  CHECK(sol::object(opts["target"]).as<std::string>() == "arm-none-eabi");
}

TEST_CASE("manifest::load parses table package with setup selection") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "fi.jlink@r0", source = "/fake/r.lua", setup = { "udev_rules", "extras" } },
      { spec = "arm.gcc@v2", source = "/fake/r.lua" }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 2);
  REQUIRE(m->packages[0]->setup.has_value());
  REQUIRE(m->packages[0]->setup->size() == 2);
  CHECK((*m->packages[0]->setup)[0] == "udev_rules");
  CHECK((*m->packages[0]->setup)[1] == "extras");
  CHECK(!m->packages[1]->setup.has_value());
}

TEST_CASE("manifest::load parses empty setup selection as explicit empty") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = { { spec = "fi.jlink@r0", source = "/fake/r.lua", setup = {} } }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  REQUIRE(m->packages[0]->setup.has_value());
  CHECK(m->packages[0]->setup->empty());
}

TEST_CASE("manifest::load errors on non-table setup field") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = { { spec = "fi.jlink@r0", source = "/fake/r.lua", setup = "udev" } }
  )" };

  CHECK_THROWS_WITH(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                    doctest::Contains("setup must be a table"));
}

TEST_CASE("manifest::load errors on non-string setup entry") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = { { spec = "fi.jlink@r0", source = "/fake/r.lua", setup = { 42 } } }
  )" };

  CHECK_THROWS_WITH(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                    doctest::Contains("setup[1] must be a non-empty string"));
}

TEST_CASE("manifest::load setup selection does not affect serialized options") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "fi.jlink@r0", source = "/fake/r.lua",
        options = { version = "9.30" }, setup = { "udev_rules" } }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->serialized_options == "{[\"version\"]=\"9.30\"}");
  CHECK(m->packages[0]->format_key() == "fi.jlink@r0{[\"version\"]=\"9.30\"}");
}

TEST_CASE("manifest::load parses mixed string and table packages") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "envy.homebrew@v4", source = "/fake/r.lua" },
      {
        spec = "arm.gcc@v2",
        source = "https://example.com/gcc.lua",
        sha256 = "abc123",
        options = { version = "13.2.0" }
      },
      { spec = "gnu.make@v1", source = "/fake/r.lua" }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 3);
  CHECK(m->packages[0]->identity == "envy.homebrew@v4");
  CHECK(m->packages[1]->identity == "arm.gcc@v2");
  CHECK(m->packages[2]->identity == "gnu.make@v1");
}

TEST_CASE("manifest::load allows platform conditionals") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {}
    if envy.PLATFORM == "darwin" then
      PACKAGES = { { spec = "envy.homebrew@v4", source = "/fake/r.lua" } }
    elseif envy.PLATFORM == "linux" then
      PACKAGES = { { spec = "system.apt@v1", source = "/fake/r.lua" } }
    elseif envy.PLATFORM == "windows" then
      PACKAGES = { { spec = "system.choco@v1", source = "/fake/r.lua" } }
    end
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  // Should have exactly one package based on current platform
  REQUIRE(m->packages.size() == 1);
#if defined(__APPLE__) && defined(__MACH__)
  CHECK(m->packages[0]->identity == "envy.homebrew@v4");
#elif defined(__linux__)
  CHECK(m->packages[0]->identity == "system.apt@v1");
#elif defined(_WIN32)
  CHECK(m->packages[0]->identity == "system.choco@v1");
#endif
}

TEST_CASE("manifest::load stores manifest path") {
  char const *script{ "-- @envy bin \"tools\"\nPACKAGES = {}" };

  auto m{ envy::manifest::load(script, fs::path("/some/project/envy.lua")) };

  CHECK(m->manifest_path == fs::path("/some/project/envy.lua"));
}

TEST_CASE("manifest::load resolves relative file paths") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      {
        spec = "local.tool@v1",
        source = "../sibling/tool.lua"
      }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/project/sub/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  auto const *local{ std::get_if<envy::pkg_cfg::local_source>(&m->packages[0]->source) };
  REQUIRE(local != nullptr);
  CHECK(local->file_path == fs::path("/project/sibling/tool.lua"));
}

// Error cases ------------------------------------------------------------

TEST_CASE("manifest::load errors on missing packages global") {
  char const *script{ "-- @envy bin \"tools\"\n-- no packages" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       "Manifest must define 'PACKAGES' global as a table",
                       std::runtime_error);
}

TEST_CASE("manifest::load errors on non-table packages") {
  char const *script{ "-- @envy bin \"tools\"\nPACKAGES = 'not a table'" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       "Manifest must define 'PACKAGES' global as a table",
                       std::runtime_error);
}

TEST_CASE("manifest::load errors on invalid package entry type") {
  char const *script{ "-- @envy bin \"tools\"\nPACKAGES = { 123 }" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("Spec entry must be string or table"),
                       std::runtime_error);
}

TEST_CASE("manifest::load errors on missing spec field") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { source = "https://example.com/foo.lua" }
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("Spec table missing required 'spec' field"),
                       std::runtime_error);
}

TEST_CASE("manifest::load errors on non-string spec field") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = 123 }
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("Spec: spec must be a string"),
                       std::runtime_error);
}

TEST_CASE("manifest::load errors on invalid spec identity format") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = { { spec = "invalid-no-at-sign", source = "/fake/r.lua" } }
  )" };

  CHECK_THROWS_WITH_AS(
      envy::manifest::load(script, fs::path("/fake/envy.lua")),
      doctest::Contains("Invalid spec identity format: invalid-no-at-sign"),
      std::runtime_error);
}

TEST_CASE("manifest::load errors on identity missing namespace") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = { { spec = "gcc@v2", source = "/fake/r.lua" } }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("Invalid spec identity format: gcc@v2"),
                       std::runtime_error);
}

TEST_CASE("manifest::load errors on identity missing version") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = { { spec = "arm.gcc@", source = "/fake/r.lua" } }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("Invalid spec identity format: arm.gcc@"),
                       std::runtime_error);
}

// Test removed - can no longer specify both url and file since we unified to 'source'

TEST_CASE("manifest::load allows url without sha256 (permissive mode)") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      {
        spec = "arm.gcc@v2",
        source = "https://example.com/gcc.lua"
      }
    }
  )" };

  auto const result{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };
  REQUIRE(result->packages.size() == 1);
  CHECK(result->packages[0]->identity == "arm.gcc@v2");
  CHECK(result->packages[0]->is_remote());
  auto const *remote{ std::get_if<envy::pkg_cfg::remote_source>(
      &result->packages[0]->source) };
  REQUIRE(remote != nullptr);
  CHECK(remote->sha256.empty());  // No SHA256 provided (permissive)
}

TEST_CASE("manifest::load errors on non-string source") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      {
        spec = "arm.gcc@v2",
        source = 123,
        sha256 = "abc"
      }
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("Spec 'source' field must be string or table"),
                       std::runtime_error);
}

TEST_CASE("manifest::load errors on non-string sha256") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      {
        spec = "arm.gcc@v2",
        source = "https://example.com/gcc.lua",
        sha256 = 123
      }
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("Spec source: sha256 must be a string"),
                       std::runtime_error);
}

TEST_CASE("manifest::load errors on non-string source (local)") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      {
        spec = "local.tool@v1",
        source = 123
      }
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("Spec 'source' field must be string or table"),
                       std::runtime_error);
}

TEST_CASE("manifest::load errors on non-table options") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      {
        spec = "arm.gcc@v2",
        source = "/fake/r.lua",
        options = "not a table"
      }
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("Spec 'options' field must be table"),
                       std::runtime_error);
}

TEST_CASE("manifest::load accepts non-string option values") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      {
        spec = "arm.gcc@v2", source = "/fake/r.lua",
        options = { version = 123, debug = true, nested = { key = "value" } }
      }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);

  // Deserialize and check
  sol::state lua;
  auto opts_result{ lua.safe_script("return " + m->packages[0]->serialized_options) };
  REQUIRE(opts_result.valid());
  sol::table opts = opts_result;
  CHECK(sol::object(opts["version"]).is<lua_Integer>());
  CHECK(sol::object(opts["version"]).as<int64_t>() == 123);
  CHECK(sol::object(opts["debug"]).is<bool>());
  CHECK(sol::object(opts["debug"]).as<bool>() == true);
  CHECK(sol::object(opts["nested"]).is<sol::table>());
}

TEST_CASE("manifest::load allows same identity with different options") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "arm.gcc@v2", source = "/fake/r.lua", options = { version = "13.2.0" } },
      { spec = "arm.gcc@v2", source = "/fake/r.lua", options = { version = "12.0.0" } }
    }
  )" };

  // Should not throw
  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };
  REQUIRE(m->packages.size() == 2);
}

TEST_CASE("manifest::load allows duplicate packages") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "arm.gcc@v2", source = "/fake/r.lua" },
      { spec = "arm.gcc@v2", source = "/fake/r.lua" }
    }
  )" };

  // Should not throw - duplicates are allowed, resolved during spec resolution
  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };
  REQUIRE(m->packages.size() == 2);
}

TEST_CASE("manifest::load errors on Lua syntax error") {
  CHECK_THROWS_AS(envy::manifest::load("-- @envy bin \"tools\"\n"
                                       "PACKAGES = { this is not valid lua }",
                                       fs::path("/fake/envy.lua")),
                  std::runtime_error);
}

TEST_CASE("manifest::load errors on Lua runtime error") {
  // `bin` is present, so the throw is Lua's, not the missing-directive check's.
  CHECK_THROWS_AS(
      envy::manifest::load("-- @envy bin \"tools\"\nerror('intentional error')",
                           fs::path("/fake/envy.lua")),
      std::runtime_error);
}

// @envy directive parsing tests -------------------------------------------

// ============================================================================
// @envy schema directive tests
// ============================================================================

TEST_CASE("parse_envy_meta extracts schema") {
  auto meta{ envy::parse_envy_meta(R"(
-- @envy schema "2"
-- @envy bin "tools"
PACKAGES = {}
)") };

  CHECK(meta.schema == 2);
}

TEST_CASE("parse_envy_meta schema defaults to 0 when absent") {
  auto meta{ envy::parse_envy_meta(R"(
-- @envy bin "tools"
PACKAGES = {}
)") };

  CHECK(meta.schema == 0);
}

TEST_CASE("parse_envy_meta rejects a schema that is not a positive integer") {
  for (char const *v : { "abc", "0", "-1", "2abc", "01", "99999" }) {
    CAPTURE(v);
    CHECK_THROWS_WITH_AS(
        envy::parse_envy_meta(std::string{ "-- @envy schema \"" } + v + "\"\n"),
        doctest::Contains("'@envy schema' must be a positive integer"),
        std::runtime_error);
  }
}

TEST_CASE("parse_envy_meta names its source in every error") {
  CHECK_THROWS_WITH_AS(envy::parse_envy_meta("-- @envy root \"maybe\"\n", "/p/envy.lua"),
                       doctest::Contains("/p/envy.lua: '@envy root'"),
                       std::runtime_error);
  auto meta{ envy::parse_envy_meta("-- @envy version \"1.2.3\"\n-- @envy typo \"x\"\n",
                                   "/p/envy.lua") };
  CHECK_THROWS_WITH_AS(meta.report_unknown("1.2.3"),
                       doctest::Contains("/p/envy.lua: unknown '@envy' directive 'typo'"),
                       std::runtime_error);
}

TEST_CASE("manifest::load populates schema field") {
  char const *script{ R"(
-- @envy schema "3"
-- @envy bin "tools"
PACKAGES = {}
)" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  CHECK(m->meta.schema == 3);
}

TEST_CASE("manifest::load schema is 1 with directive") {
  char const *script{ R"(
-- @envy schema "1"
-- @envy bin "tools"
PACKAGES = {}
)" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  CHECK(m->meta.schema == 1);
}

TEST_CASE("manifest::load schema defaults to 0 when absent") {
  char const *script{ R"(
-- @envy bin "tools"
PACKAGES = {}
)" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  CHECK(m->meta.schema == 0);
}

TEST_CASE("parse_envy_meta extracts version") {
  auto directives{ envy::parse_envy_meta(R"(
-- @envy version "1.2.3"
PACKAGES = {}
)") };

  REQUIRE(directives.version.has_value());
  CHECK(*directives.version == "1.2.3");
  CHECK_FALSE(directives.cache_local.has_value());
  CHECK_FALSE(directives.declared_cache_mode.has_value());
  CHECK_FALSE(directives.state_dir.has_value());
  CHECK_FALSE(directives.mirror.has_value());
}

TEST_CASE("parse_envy_meta extracts all directives") {
  auto directives{ envy::parse_envy_meta(R"(
-- @envy version "2.0.0"
-- @envy cache-local "out/.envy"
-- @envy cache-mode "local"
-- @envy state-dir "out/state"
-- @envy mirror "https://internal.corp/releases"
PACKAGES = {}
)") };

  REQUIRE(directives.version.has_value());
  CHECK(*directives.version == "2.0.0");
  REQUIRE(directives.cache_local.has_value());
  CHECK(*directives.cache_local == "out/.envy");
  REQUIRE(directives.declared_cache_mode.has_value());
  CHECK(*directives.declared_cache_mode == envy::cache_mode::LOCAL);
  REQUIRE(directives.state_dir.has_value());
  CHECK(*directives.state_dir == "out/state");
  REQUIRE(directives.mirror.has_value());
  CHECK(*directives.mirror == "https://internal.corp/releases");
}

TEST_CASE("parse_envy_meta reads cache-mode as one of two modes") {
  auto const mode{ [](std::string const &value) {
    return envy::parse_envy_meta("-- @envy cache-mode \"" + value + "\"\n")
        .declared_cache_mode;
  } };
  CHECK(mode("local") == envy::cache_mode::LOCAL);
  CHECK(mode("shared") == envy::cache_mode::SHARED);
  CHECK_THROWS_WITH_AS(
      mode("Shared"),
      doctest::Contains("'@envy cache-mode' must be \"local\" or \"shared\", got: "
                        "'Shared'"),
      std::runtime_error);
}

TEST_CASE("envy_meta::cache_request carries ENVY_CACHE_MODE_OVERRIDE, unparsed") {
  auto const meta{ envy::parse_envy_meta("-- @envy cache-local \"out/.envy\"\n") };
  auto const carried{ [&](char const *value) {
    envy::test_env_scope const env{ envy::kCacheModeOverrideEnv, value };
    return meta.cache_request(std::nullopt, "/repo").mode_override;
  } };

  CHECK(carried("shared") == "shared");
  CHECK(carried("local") == "local");
  CHECK(carried("bogus") == "bogus");  // refused only where resolution would use it
  CHECK_FALSE(carried(nullptr).has_value());
  CHECK_FALSE(carried("").has_value());  // as the launchers read it

  envy::test_env_scope const env{ envy::kCacheModeOverrideEnv, "shared" };
  auto const req{ meta.cache_request("/explicit", "/repo") };
  CHECK(req.cli_override == std::filesystem::path{ "/explicit" });
  CHECK(req.cache_local == "out/.envy");
  CHECK(req.manifest_dir == std::filesystem::path{ "/repo" });
}

TEST_CASE("parse_envy_meta returns empty for missing directives") {
  auto directives{ envy::parse_envy_meta(R"(
-- This manifest has no @envy directives
PACKAGES = {}
)") };

  CHECK_FALSE(directives.version.has_value());
  CHECK_FALSE(directives.cache_local.has_value());
  CHECK_FALSE(directives.declared_cache_mode.has_value());
  CHECK_FALSE(directives.state_dir.has_value());
  CHECK_FALSE(directives.mirror.has_value());
}

TEST_CASE("parse_envy_meta handles whitespace variants") {
  auto directives{ envy::parse_envy_meta(
      "--   @envy   version   \"1.0.0\"\n"
      "--\t@envy\tcache-local\t\"out/.envy\"\n"
      "--\t@envy\tcache-mode\t\"shared\"\n"
      "PACKAGES = {}\n") };

  REQUIRE(directives.version.has_value());
  CHECK(*directives.version == "1.0.0");
  REQUIRE(directives.cache_local.has_value());
  CHECK(*directives.cache_local == "out/.envy");
  REQUIRE(directives.declared_cache_mode.has_value());
  CHECK(*directives.declared_cache_mode == envy::cache_mode::SHARED);
}

TEST_CASE("parse_envy_meta finds directives anywhere in file") {
  std::string script;
  for (int i = 0; i < 50; ++i) { script += "-- line " + std::to_string(i) + "\n"; }
  script += "-- @envy version \"4.5.6\"\n";
  script += "PACKAGES = {}\n";

  auto const meta{ envy::parse_envy_meta(script) };

  REQUIRE(meta.version.has_value());
  CHECK(*meta.version == "4.5.6");
}

TEST_CASE("parse_envy_meta records unknown directives rather than failing") {
  // An older envy must read past a newer key to reach `version` and re-exec.
  auto directives{ envy::parse_envy_meta(R"(
-- @envy version "1.0.0"
-- @envy unknown "some-value"
-- @envy future-directive "another-value"
PACKAGES = {}
)") };

  REQUIRE(directives.version.has_value());
  CHECK(*directives.version == "1.0.0");
  CHECK(directives.unknown == std::vector<std::string>{ "unknown", "future-directive" });
}

TEST_CASE("envy_meta::report_unknown errors only for the envy the manifest pins") {
  auto const meta{ [](std::optional<std::string> version) {
    envy::envy_meta m;
    m.version = std::move(version);
    m.unknown = { "cache-locl" };
    return m;
  } };
  // Written for this envy, so the key is a typo.
  CHECK_THROWS_WITH_AS(meta("1.2.3").report_unknown("1.2.3"),
                       doctest::Contains("unknown '@envy' directive 'cache-locl'"),
                       std::runtime_error);
  // Not this envy's manifest to judge: warn. A 0.0.0 dev build says nothing of its keys.
  CHECK_NOTHROW(meta("1.2.4").report_unknown("1.2.3"));
  CHECK_NOTHROW(meta(std::nullopt).report_unknown("1.2.3"));
  CHECK_NOTHROW(meta("0.0.0").report_unknown("0.0.0"));
  CHECK_NOTHROW(envy::envy_meta{ .version = "1.2.3" }.report_unknown("1.2.3"));
}

TEST_CASE("manifest::load populates directives field") {
  char const *script{ R"(
-- @envy version "1.2.3"
-- @envy bin "tools"
-- @envy cache-local "out/.envy"
PACKAGES = {}
)" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->meta.version.has_value());
  CHECK(*m->meta.version == "1.2.3");
  REQUIRE(m->meta.bin.has_value());
  CHECK(*m->meta.bin == "tools");
  REQUIRE(m->meta.cache_local.has_value());
  CHECK(*m->meta.cache_local == "out/.envy");
  CHECK_FALSE(m->meta.mirror.has_value());
}

TEST_CASE("parse_envy_meta extracts bin") {
  auto directives{ envy::parse_envy_meta(R"(
-- @envy bin "tools/bin"
PACKAGES = {}
)") };

  REQUIRE(directives.bin.has_value());
  CHECK(*directives.bin == "tools/bin");
}

TEST_CASE("parse_envy_meta rejects the removed bin-dir spelling") {
  // The hooks only ever read `bin`, so a bin-dir project never activated (#448).
  CHECK_THROWS_WITH_AS(envy::parse_envy_meta("-- @envy bin-dir \"tools\"\n"),
                       doctest::Contains("'@envy bin-dir' directive removed"),
                       std::runtime_error);
}

TEST_CASE("parse_envy_meta extracts bin with path separators") {
  auto directives{ envy::parse_envy_meta(R"(
-- @envy bin "../sibling/tools"
PACKAGES = {}
)") };

  REQUIRE(directives.bin.has_value());
  CHECK(*directives.bin == "../sibling/tools");
}

TEST_CASE("parse_envy_meta rejects a bin that is not anchored on the manifest") {
  // An absolute bin dir breaks every other checkout, and '~'/'$' never expanded -- they
  // would name a literal directory. Both are the trap cache-local's validator exists for.
  CHECK_THROWS_WITH_AS(envy::parse_envy_meta("-- @envy bin \"/opt/tools\"\n"),
                       doctest::Contains("'@envy bin'"),
                       std::runtime_error);
  CHECK_THROWS_AS(envy::parse_envy_meta("-- @envy bin \"C:/tools\"\n"),
                  std::runtime_error);
  CHECK_THROWS_AS(envy::parse_envy_meta("-- @envy bin \"~/tools\"\n"), std::runtime_error);
  CHECK_THROWS_AS(envy::parse_envy_meta("-- @envy bin \"$HOME/tools\"\n"),
                  std::runtime_error);
  // '@envy bin ""' is what init used to stamp when no relative path existed between the
  // project and the bin dir; init now refuses that up front, and this is the backstop.
  CHECK_THROWS_AS(envy::parse_envy_meta("-- @envy bin \"\"\n"), std::runtime_error);
}

TEST_CASE("manifest::load errors on missing bin directive") {
  char const *script{ R"(
-- @envy version "1.0.0"
PACKAGES = {}
)" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       "Manifest missing required '@envy bin' directive.\n"
                       "Add to manifest header, e.g.: -- @envy bin \"tools\"",
                       std::runtime_error);
}

// ============================================================================
// @envy deploy (removed) tests
// ============================================================================

TEST_CASE("parse_envy_meta reads past a removed deploy, which only its pin rejects") {
  // An older pin still reads deploy: throwing at parse would stop the re-exec to it.
  auto const meta{ envy::parse_envy_meta(
      "-- @envy version \"1.2.3\"\n-- @envy deploy \"true\"\n",
      "/p/envy.lua") };
  CHECK(meta.unknown == std::vector<std::string>{ "deploy" });
  CHECK_NOTHROW(meta.report_unknown("1.2.4"));
  CHECK_THROWS_WITH_AS(
      meta.report_unknown("1.2.3"),
      doctest::Contains("/p/envy.lua: '@envy deploy' directive removed: install always "
                        "stamps product scripts; delete it"),
      std::runtime_error);
}

// ============================================================================
// @envy platforms directive tests
// ============================================================================

TEST_CASE("parse_envy_meta keeps platforms verbatim, unknown values included") {
  for (char const *v : { "posix", "all", "linux" }) {  // install validates, not parsing
    CAPTURE(v);
    CHECK(envy::parse_envy_meta(std::string{ "-- @envy platforms \"" } + v +
                                "\"\nPACKAGES = {}\n")
              .platforms == v);
  }
  CHECK_FALSE(envy::parse_envy_meta("PACKAGES = {}\n").platforms.has_value());
}

TEST_CASE("envy_meta::require_host refuses only a declaration that leaves the host out") {
#ifdef _WIN32
  char const *const host{ "windows" };
  char const *const other{ "posix" };
#else
  char const *const host{ "posix" };
  char const *const other{ "windows" };
#endif
  auto const meta{ [](std::optional<std::string> platforms) {
    envy::envy_meta m;
    m.platforms = std::move(platforms);
    return m;
  } };
  for (auto const &passes : { std::optional<std::string>{},
                              std::optional<std::string>{ host },
                              std::optional<std::string>{ "all" },
                              std::optional<std::string>{ "linux" } }) {  // a newer envy's
    CAPTURE(passes.value_or("(absent)"));
    CHECK_NOTHROW(meta(passes).require_host("install"));
  }
  std::string const refusal{ std::string{ "vendor: '@envy platforms \"" } + other +
                             "\"' excludes this host's OS" };
  CHECK_THROWS_WITH(meta(other).require_host("vendor"),
                    doctest::Contains(refusal.c_str()));
}

// ============================================================================
// @envy root directive tests
// ============================================================================

TEST_CASE("parse_envy_meta extracts root true") {
  auto directives{ envy::parse_envy_meta(R"(
-- @envy bin "tools"
-- @envy root "true"
PACKAGES = {}
)") };

  REQUIRE(directives.root.has_value());
  CHECK(*directives.root == true);
}

TEST_CASE("parse_envy_meta extracts root false") {
  auto directives{ envy::parse_envy_meta(R"(
-- @envy bin "tools"
-- @envy root "false"
PACKAGES = {}
)") };

  REQUIRE(directives.root.has_value());
  CHECK(*directives.root == false);
}

TEST_CASE("parse_envy_meta root absent yields nullopt") {
  auto directives{ envy::parse_envy_meta(R"(
-- @envy bin "tools"
PACKAGES = {}
)") };

  CHECK_FALSE(directives.root.has_value());
}

TEST_CASE("parse_envy_meta rejects a root that is not true or false") {
  // ps1's `-ne` read "FALSE" as false; every other reader took it as root (#448).
  for (char const *v : { "maybe", "FALSE", "False" }) {
    CAPTURE(v);
    CHECK_THROWS_WITH_AS(
        envy::parse_envy_meta(std::string{ "-- @envy root \"" } + v + "\"\n"),
        doctest::Contains("'@envy root' must be \"true\" or \"false\""),
        std::runtime_error);
  }
}

// ============================================================================
// PACKAGE_DEPOTS global tests
// ============================================================================

TEST_CASE("parse_envy_meta: package-depot directive is a hard error") {
  CHECK_THROWS_WITH_AS(envy::parse_envy_meta(R"(
-- @envy bin "tools"
-- @envy package-depot "https://example.com/depot.txt"
PACKAGES = {}
)"),
                       doctest::Contains("'@envy package-depot' directive removed"),
                       std::runtime_error);
}

TEST_CASE("PACKAGE_DEPOTS: absent yields empty depot config") {
  auto m{ envy::manifest::load("-- @envy bin \"tools\"\nPACKAGES = {}",
                               fs::path("/fake/envy.lua")) };
  CHECK(m->package_depots.empty());
}

TEST_CASE("PACKAGE_DEPOTS: single string entry") {
  auto m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = { "https://example.com/depot.txt" }
)",
                               fs::path("/fake/envy.lua")) };

  REQUIRE(m->package_depots.size() == 1);
  auto const *uri{ std::get_if<envy::manifest::depot_uri>(&m->package_depots[0]) };
  REQUIRE(uri);
  CHECK(uri->url == "https://example.com/depot.txt");
}

TEST_CASE("PACKAGE_DEPOTS: multiple string entries keep declaration order") {
  auto m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = {
  "https://example.com/darwin-arm64.txt",
  "https://example.com/linux-x86_64.txt",
  "s3://bucket/depot.txt",
}
)",
                               fs::path("/fake/envy.lua")) };

  REQUIRE(m->package_depots.size() == 3);
  CHECK(std::get<envy::manifest::depot_uri>(m->package_depots[0]).url ==
        "https://example.com/darwin-arm64.txt");
  CHECK(std::get<envy::manifest::depot_uri>(m->package_depots[1]).url ==
        "https://example.com/linux-x86_64.txt");
  CHECK(std::get<envy::manifest::depot_uri>(m->package_depots[2]).url ==
        "s3://bucket/depot.txt");
}

TEST_CASE("PACKAGE_DEPOTS: computed string entry captures evaluated value") {
  auto m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = { "https://example.com/depot-" .. envy.PLATFORM_ARCH .. ".txt" }
)",
                               fs::path("/fake/envy.lua")) };

  REQUIRE(m->package_depots.size() == 1);
  auto const &url{ std::get<envy::manifest::depot_uri>(m->package_depots[0]).url };
  CHECK(url.starts_with("https://example.com/depot-"));
  CHECK(url.ends_with(".txt"));
  CHECK(url.size() > std::string{ "https://example.com/depot-.txt" }.size());
}

TEST_CASE("PACKAGE_DEPOTS: table entry with FETCH only has empty DEPENDS") {
  auto m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = { { FETCH = function(ctx) return {} end } }
)",
                               fs::path("/fake/envy.lua")) };

  REQUIRE(m->package_depots.size() == 1);
  auto const *fn{ std::get_if<envy::manifest::depot_fetch_fn>(&m->package_depots[0]) };
  REQUIRE(fn);
  CHECK(fn->depends.empty());
  CHECK(fn->lua_index == 1);
}

TEST_CASE("PACKAGE_DEPOTS: table entry captures DEPENDS identities") {
  auto m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = {
  {
    DEPENDS = { "tools.jfrog@v1", "tools.aws@v2" },
    FETCH = function(ctx) return {} end,
  },
}
)",
                               fs::path("/fake/envy.lua")) };

  REQUIRE(m->package_depots.size() == 1);
  auto const &fn{ std::get<envy::manifest::depot_fetch_fn>(m->package_depots[0]) };
  REQUIRE(fn.depends.size() == 2);
  CHECK(fn.depends[0] == "tools.jfrog@v1");
  CHECK(fn.depends[1] == "tools.aws@v2");
}

TEST_CASE("PACKAGE_DEPOTS: mixed string and table entries") {
  auto m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = {
  "https://cdn.example.com/public.txt",
  { FETCH = function(ctx) return {} end },
  "s3://bucket/depot.txt",
}
)",
                               fs::path("/fake/envy.lua")) };

  REQUIRE(m->package_depots.size() == 3);
  CHECK(std::holds_alternative<envy::manifest::depot_uri>(m->package_depots[0]));
  auto const &fn{ std::get<envy::manifest::depot_fetch_fn>(m->package_depots[1]) };
  CHECK(fn.lua_index == 2);
  CHECK(std::holds_alternative<envy::manifest::depot_uri>(m->package_depots[2]));
}

TEST_CASE("PACKAGE_DEPOTS: non-table global is an error") {
  CHECK_THROWS_WITH_AS(
      envy::manifest::load("-- @envy bin \"tools\"\nPACKAGES = {}\nPACKAGE_DEPOTS = 42",
                           fs::path("/fake/envy.lua")),
      doctest::Contains("PACKAGE_DEPOTS must be a table"),
      std::runtime_error);
}

TEST_CASE("PACKAGE_DEPOTS: entry neither string nor table is an error") {
  CHECK_THROWS_WITH_AS(
      envy::manifest::load(
          "-- @envy bin \"tools\"\nPACKAGES = {}\nPACKAGE_DEPOTS = { 42 }",
          fs::path("/fake/envy.lua")),
      doctest::Contains("must be a URI string or a {DEPENDS, FETCH} table"),
      std::runtime_error);
}

TEST_CASE("PACKAGE_DEPOTS: empty string entry is an error") {
  CHECK_THROWS_WITH_AS(
      envy::manifest::load(
          "-- @envy bin \"tools\"\nPACKAGES = {}\nPACKAGE_DEPOTS = { \"\" }",
          fs::path("/fake/envy.lua")),
      doctest::Contains("non-empty URI string"),
      std::runtime_error);
}

TEST_CASE("PACKAGE_DEPOTS: table entry without FETCH is an error") {
  CHECK_THROWS_WITH_AS(
      envy::manifest::load(
          "-- @envy bin \"tools\"\nPACKAGES = {}\nPACKAGE_DEPOTS = { { DEPENDS = {} } }",
          fs::path("/fake/envy.lua")),
      doctest::Contains("requires a FETCH function"),
      std::runtime_error);
}

TEST_CASE("PACKAGE_DEPOTS: non-function FETCH is an error") {
  CHECK_THROWS_WITH_AS(
      envy::manifest::load(
          "-- @envy bin \"tools\"\nPACKAGES = {}\nPACKAGE_DEPOTS = { { FETCH = \"x\" } }",
          fs::path("/fake/envy.lua")),
      doctest::Contains("requires a FETCH function"),
      std::runtime_error);
}

TEST_CASE("PACKAGE_DEPOTS: non-table DEPENDS is an error") {
  CHECK_THROWS_WITH_AS(envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = { { DEPENDS = "tools.jfrog@v1", FETCH = function() end } }
)",
                                            fs::path("/fake/envy.lua")),
                       doctest::Contains("DEPENDS must be a table"),
                       std::runtime_error);
}

TEST_CASE("PACKAGE_DEPOTS: non-string DEPENDS entry is an error") {
  CHECK_THROWS_WITH_AS(envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = { { DEPENDS = { 42 }, FETCH = function() end } }
)",
                                            fs::path("/fake/envy.lua")),
                       doctest::Contains("DEPENDS[1] must be a non-empty string"),
                       std::runtime_error);
}

TEST_CASE("PACKAGE_DEPOTS: run_depot_fetch passes ctx and returns raw text") {
  auto m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = {
  {
    DEPENDS = { "tools.jfrog@v1" },
    FETCH = function(ctx)
      return ctx.tmp_dir .. "|" .. ctx.deps["tools.jfrog@v1"].pkg_path
    end,
  },
}
)",
                               fs::path("/fake/envy.lua")) };

  // ctx.tmp_dir and ctx.deps[].pkg_path are both normalized at the Lua boundary, so a
  // FETCH function sees one separator spelling whatever the caller passed.
#ifdef _WIN32
  auto const tmp{ fs::path("C:\\fake\\tmp") };
  char const *dep{ "C:/fake/pkg" };
  char const *expected{ "C:\\fake\\tmp|C:\\fake\\pkg" };
#else
  auto const tmp{ fs::path("/fake/tmp") };
  char const *dep{ "/fake/pkg" };
  char const *expected{ "/fake/tmp|/fake/pkg" };
#endif
  auto const result{ m->run_depot_fetch(1, nullptr, tmp, { { "tools.jfrog@v1", dep } }) };
  auto const *text{ std::get_if<std::string>(&result) };
  REQUIRE(text);
  CHECK(*text == expected);
}

TEST_CASE("PACKAGE_DEPOTS: run_depot_fetch converts entries table") {
  auto m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = {
  {
    FETCH = function(ctx)
      return {
        { url = "https://cdn/pkg@v1-darwin-arm64-blake3-aaaa.tar.zst",
          sha256 = string.rep("a", 64) },
        { url = "/local/pkg@v2-linux-x86_64-blake3-bbbb.tar.zst" },
      }
    end,
  },
}
)",
                               fs::path("/fake/envy.lua")) };

  auto const result{ m->run_depot_fetch(1, nullptr, fs::path("/fake/tmp"), {}) };
  auto const *entries{ std::get_if<std::vector<envy::depot_entry>>(&result) };
  REQUIRE(entries);
  REQUIRE(entries->size() == 2);
  CHECK((*entries)[0].url == "https://cdn/pkg@v1-darwin-arm64-blake3-aaaa.tar.zst");
  REQUIRE((*entries)[0].sha256.has_value());
  CHECK(*(*entries)[0].sha256 == std::string(64, 'a'));
  CHECK((*entries)[1].url == "/local/pkg@v2-linux-x86_64-blake3-bbbb.tar.zst");
  CHECK_FALSE((*entries)[1].sha256.has_value());
}

TEST_CASE("PACKAGE_DEPOTS: run_depot_fetch rejects invalid return shape") {
  auto m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = { { FETCH = function(ctx) return 42 end } }
)",
                               fs::path("/fake/envy.lua")) };

  CHECK_THROWS_WITH_AS(m->run_depot_fetch(1, nullptr, fs::path("/fake/tmp"), {}),
                       doctest::Contains("FETCH must return"),
                       std::runtime_error);
}

TEST_CASE("PACKAGE_DEPOTS: run_depot_fetch surfaces Lua errors") {
  auto m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = { { FETCH = function(ctx) error("boom") end } }
)",
                               fs::path("/fake/envy.lua")) };

  CHECK_THROWS_WITH_AS(m->run_depot_fetch(1, nullptr, fs::path("/fake/tmp"), {}),
                       doctest::Contains("FETCH failed"),
                       std::runtime_error);
}

TEST_CASE("PACKAGE_DEPOTS: run_depot_fetch rejects entry without url") {
  auto m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = {}
PACKAGE_DEPOTS = { { FETCH = function(ctx) return { { sha256 = string.rep("a", 64) } } end } }
)",
                               fs::path("/fake/envy.lua")) };

  CHECK_THROWS_WITH_AS(m->run_depot_fetch(1, nullptr, fs::path("/fake/tmp"), {}),
                       doctest::Contains("require a non-empty 'url'"),
                       std::runtime_error);
}

// ============================================================================
// manifest::discover() with root directive tests
// ============================================================================

TEST_CASE("manifest::discover with root=false continues search upward") {
  // Create temp structure: parent/child where child has root=false
  auto temp_root{ fs::canonical(fs::temp_directory_path()) / "envy-test-root-false" };
  auto parent_dir{ temp_root / "parent" };
  auto child_dir{ parent_dir / "child" };

  fs::create_directories(child_dir);

  // Parent manifest: root=true (default, stops search)
  std::ofstream parent_manifest{ parent_dir / "envy.lua" };
  parent_manifest << "-- @envy bin \"tools\"\nPACKAGES = {}\n";
  parent_manifest.close();

  // Child manifest: root=false (continues search)
  std::ofstream child_manifest{ child_dir / "envy.lua" };
  child_manifest << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  child_manifest.close();

  auto result{ envy::manifest::discover(false, child_dir) };

  // Should find parent (root=true) instead of child (root=false)
  REQUIRE(result.has_value());
  CHECK(result->path.parent_path() == parent_dir);

  fs::remove_all(temp_root);
}

TEST_CASE("manifest::discover with root=true stops immediately") {
  auto temp_root{ fs::canonical(fs::temp_directory_path()) / "envy-test-root-true" };
  auto parent_dir{ temp_root / "parent" };
  auto child_dir{ parent_dir / "child" };

  fs::create_directories(child_dir);

  // Parent manifest
  std::ofstream parent_manifest{ parent_dir / "envy.lua" };
  parent_manifest << "-- @envy bin \"tools\"\nPACKAGES = {}\n";
  parent_manifest.close();

  // Child manifest: root=true (default)
  std::ofstream child_manifest{ child_dir / "envy.lua" };
  child_manifest << "-- @envy bin \"tools\"\n-- @envy root \"true\"\nPACKAGES = {}\n";
  child_manifest.close();

  auto result{ envy::manifest::discover(false, child_dir) };

  // Should stop at child (root=true)
  REQUIRE(result.has_value());
  CHECK(result->path.parent_path() == child_dir);

  fs::remove_all(temp_root);
}

TEST_CASE("manifest::discover with all root=false uses closest to filesystem root") {
  // Create 3-level structure: grandparent/parent/child, all root=false
  auto temp_root{ fs::canonical(fs::temp_directory_path()) / "envy-test-all-root-false" };
  auto grandparent_dir{ temp_root / "grandparent" };
  auto parent_dir{ grandparent_dir / "parent" };
  auto child_dir{ parent_dir / "child" };

  fs::create_directories(child_dir);

  // All manifests have root=false
  std::ofstream grandparent_manifest{ grandparent_dir / "envy.lua" };
  grandparent_manifest
      << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  grandparent_manifest.close();

  std::ofstream parent_manifest{ parent_dir / "envy.lua" };
  parent_manifest << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  parent_manifest.close();

  std::ofstream child_manifest{ child_dir / "envy.lua" };
  child_manifest << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  child_manifest.close();

  auto result{ envy::manifest::discover(false, child_dir) };

  // Should use grandparent (closest to filesystem root among non-roots)
  REQUIRE(result.has_value());
  CHECK(result->path.parent_path() == grandparent_dir);

  fs::remove_all(temp_root);
}

TEST_CASE("manifest::discover F-T-F uses middle (root=true) manifest") {
  // 3-level: grandparent(F) -> parent(T) -> child(F)
  auto temp_root{ fs::canonical(fs::temp_directory_path()) / "envy-test-ftf" };
  auto grandparent_dir{ temp_root / "grandparent" };
  auto parent_dir{ grandparent_dir / "parent" };
  auto child_dir{ parent_dir / "child" };

  fs::create_directories(child_dir);

  std::ofstream grandparent_manifest{ grandparent_dir / "envy.lua" };
  grandparent_manifest
      << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  grandparent_manifest.close();

  std::ofstream parent_manifest{ parent_dir / "envy.lua" };
  parent_manifest << "-- @envy bin \"tools\"\n-- @envy root \"true\"\nPACKAGES = {}\n";
  parent_manifest.close();

  std::ofstream child_manifest{ child_dir / "envy.lua" };
  child_manifest << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  child_manifest.close();

  auto result{ envy::manifest::discover(false, child_dir) };

  // Should stop at parent (root=true)
  REQUIRE(result.has_value());
  CHECK(result->path.parent_path() == parent_dir);

  fs::remove_all(temp_root);
}

TEST_CASE("manifest::discover F-F with no grandparent uses parent") {
  // 2-level: parent(F) -> child(F), no grandparent manifest
  auto temp_root{ fs::canonical(fs::temp_directory_path()) /
                  "envy-test-ff-no-grandparent" };
  auto parent_dir{ temp_root / "parent" };
  auto child_dir{ parent_dir / "child" };

  fs::create_directories(child_dir);

  std::ofstream parent_manifest{ parent_dir / "envy.lua" };
  parent_manifest << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  parent_manifest.close();

  std::ofstream child_manifest{ child_dir / "envy.lua" };
  child_manifest << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  child_manifest.close();

  auto result{ envy::manifest::discover(false, child_dir) };

  // Should use parent (closest to root among non-roots, no grandparent manifest exists)
  REQUIRE(result.has_value());
  CHECK(result->path.parent_path() == parent_dir);

  fs::remove_all(temp_root);
}

TEST_CASE("manifest::discover F with no parent skips to grandparent") {
  // 3-level: grandparent(F) -> parent(no manifest) -> child(F)
  auto temp_root{ fs::canonical(fs::temp_directory_path()) /
                  "envy-test-f-skip-grandparent" };
  auto grandparent_dir{ temp_root / "grandparent" };
  auto parent_dir{ grandparent_dir / "parent" };
  auto child_dir{ parent_dir / "child" };

  fs::create_directories(child_dir);

  std::ofstream grandparent_manifest{ grandparent_dir / "envy.lua" };
  grandparent_manifest
      << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  grandparent_manifest.close();

  // No manifest in parent_dir

  std::ofstream child_manifest{ child_dir / "envy.lua" };
  child_manifest << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  child_manifest.close();

  auto result{ envy::manifest::discover(false, child_dir) };

  // Should use grandparent (closest to root, skipping parent which has no manifest)
  REQUIRE(result.has_value());
  CHECK(result->path.parent_path() == grandparent_dir);

  fs::remove_all(temp_root);
}

TEST_CASE("manifest::discover with only child manifest (root=false) uses child") {
  // Single manifest with root=false, no parents
  auto temp_root{ fs::canonical(fs::temp_directory_path()) /
                  "envy-test-single-root-false" };
  auto child_dir{ temp_root / "child" };

  fs::create_directories(child_dir);

  std::ofstream child_manifest{ child_dir / "envy.lua" };
  child_manifest << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  child_manifest.close();

  auto result{ envy::manifest::discover(false, child_dir) };

  // Should use child even though root=false (only manifest in tree)
  REQUIRE(result.has_value());
  CHECK(result->path.parent_path() == child_dir);

  fs::remove_all(temp_root);
}

// ============================================================================
// manifest::discover(nearest=true) tests
// ============================================================================

TEST_CASE("manifest::discover nearest returns first envy.lua found") {
  // Create parent/child where child has root=false, parent has root=true
  auto temp_root{ fs::canonical(fs::temp_directory_path()) / "envy-test-nearest-basic" };
  auto parent_dir{ temp_root / "parent" };
  auto child_dir{ parent_dir / "child" };

  fs::create_directories(child_dir);

  std::ofstream parent_manifest{ parent_dir / "envy.lua" };
  parent_manifest << "-- @envy bin \"tools\"\nPACKAGES = {}\n";
  parent_manifest.close();

  std::ofstream child_manifest{ child_dir / "envy.lua" };
  child_manifest << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  child_manifest.close();

  // Normal discover walks up to parent (root=true)
  auto normal_result{ envy::manifest::discover(false, child_dir) };
  REQUIRE(normal_result.has_value());
  CHECK(normal_result->path.parent_path() == parent_dir);

  // Nearest discover returns child immediately
  auto nearest_result{ envy::manifest::discover(true, child_dir) };
  REQUIRE(nearest_result.has_value());
  CHECK(nearest_result->path.parent_path() == child_dir);

  fs::remove_all(temp_root);
}

TEST_CASE("manifest::discover nearest ignores root directive") {
  // Child has root=true, but nearest should still return it (first found)
  auto temp_root{ fs::canonical(fs::temp_directory_path()) /
                  "envy-test-nearest-root-true" };
  auto parent_dir{ temp_root / "parent" };
  auto child_dir{ parent_dir / "child" };

  fs::create_directories(child_dir);

  std::ofstream parent_manifest{ parent_dir / "envy.lua" };
  parent_manifest << "-- @envy bin \"tools\"\nPACKAGES = {}\n";
  parent_manifest.close();

  std::ofstream child_manifest{ child_dir / "envy.lua" };
  child_manifest << "-- @envy bin \"tools\"\n-- @envy root \"true\"\nPACKAGES = {}\n";
  child_manifest.close();

  auto result{ envy::manifest::discover(true, child_dir) };
  REQUIRE(result.has_value());
  CHECK(result->path.parent_path() == child_dir);

  fs::remove_all(temp_root);
}

TEST_CASE("manifest::discover nearest from subdirectory without manifest") {
  // Start in a subdirectory that has no envy.lua; nearest should find parent's
  auto temp_root{ fs::canonical(fs::temp_directory_path()) / "envy-test-nearest-subdir" };
  auto parent_dir{ temp_root / "parent" };
  auto sub_dir{ parent_dir / "subdir" };

  fs::create_directories(sub_dir);

  std::ofstream parent_manifest{ parent_dir / "envy.lua" };
  parent_manifest << "-- @envy bin \"tools\"\n-- @envy root \"false\"\nPACKAGES = {}\n";
  parent_manifest.close();

  auto result{ envy::manifest::discover(true, sub_dir) };
  REQUIRE(result.has_value());
  CHECK(result->path.parent_path() == parent_dir);

  fs::remove_all(temp_root);
}

// ============================================================================
// BUNDLES table tests
// ============================================================================

TEST_CASE("manifest::load parses package with bundle alias") {
  char const *script{ R"(
    -- @envy bin "tools"
    BUNDLES = {
      toolchain = {
        identity = "acme.toolchain@v1",
        source = "https://example.com/toolchain.tar.gz"
      }
    }
    PACKAGES = {
      {
        spec = "arm.gcc@v2",
        bundle = "toolchain"
      }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->identity == "arm.gcc@v2");
  CHECK(m->packages[0]->is_bundle_source());
  CHECK(m->packages[0]->bundle_identity.has_value());
  CHECK(*m->packages[0]->bundle_identity == "acme.toolchain@v1");

  auto const *bundle_src{ std::get_if<envy::pkg_cfg::bundle_source>(
      &m->packages[0]->source) };
  REQUIRE(bundle_src);
  CHECK(bundle_src->bundle_identity == "acme.toolchain@v1");
}

TEST_CASE("manifest::load parses package with inline bundle") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      {
        spec = "arm.gcc@v2",
        bundle = {
          identity = "inline.bundle@v1",
          source = "https://example.com/inline.tar.gz"
        }
      }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->identity == "arm.gcc@v2");
  CHECK(m->packages[0]->is_bundle_source());
  CHECK(*m->packages[0]->bundle_identity == "inline.bundle@v1");
}

TEST_CASE("manifest::load refuses a spec with its bundle's identity") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "acme.gcc@v1", bundle = { identity = "acme.gcc@v1", source = "b" } }
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("spec 'acme.gcc@v1' has its bundle's identity"),
                       std::runtime_error);
}

TEST_CASE("manifest::load errors on unknown bundle alias") {
  char const *script{ R"(
    -- @envy bin "tools"
    BUNDLES = {}
    PACKAGES = {
      {
        spec = "arm.gcc@v2",
        bundle = "nonexistent"
      }
    }
  )" };

  CHECK_THROWS_WITH_AS(
      envy::manifest::load(script, fs::path("/fake/envy.lua")),
      doctest::Contains("Bundle alias 'nonexistent' not found in the BUNDLES table of "
                        "this manifest or of the manifest that declared it, for spec "
                        "'arm.gcc@v2'"),
      std::runtime_error);
}

TEST_CASE("manifest::load errors on package with both source and bundle") {
  char const *script{ R"(
    -- @envy bin "tools"
    BUNDLES = {
      tc = { identity = "acme.tc@v1", source = "https://example.com/tc.tar.gz" }
    }
    PACKAGES = {
      {
        spec = "arm.gcc@v2",
        source = "https://example.com/gcc.lua",
        bundle = "tc"
      }
    }
  )" };

  CHECK_THROWS_WITH_AS(
      envy::manifest::load(script, fs::path("/fake/envy.lua")),
      doctest::Contains("Package cannot specify both 'source' and 'bundle' fields"),
      std::runtime_error);
}

TEST_CASE("manifest::load errors on bundle package without spec") {
  char const *script{ R"(
    -- @envy bin "tools"
    BUNDLES = {
      tc = { identity = "acme.tc@v1", source = "https://example.com/tc.tar.gz" }
    }
    PACKAGES = {
      {
        bundle = "tc"
      }
    }
  )" };

  CHECK_THROWS_WITH_AS(
      envy::manifest::load(script, fs::path("/fake/envy.lua")),
      doctest::Contains("Package with 'bundle' field requires 'spec' field"),
      std::runtime_error);
}

TEST_CASE("manifest::load parses package with bundle and options") {
  char const *script{ R"(
    -- @envy bin "tools"
    BUNDLES = {
      tc = { identity = "acme.tc@v1", source = "https://example.com/tc.tar.gz" }
    }
    PACKAGES = {
      {
        spec = "arm.gcc@v2",
        bundle = "tc",
        options = { version = "13.2.0" }
      }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->identity == "arm.gcc@v2");
  CHECK(m->packages[0]->is_bundle_source());

  // Check options are preserved
  sol::state lua;
  auto opts_result{ lua.safe_script("return " + m->packages[0]->serialized_options) };
  REQUIRE(opts_result.valid());
  sol::table opts = opts_result;
  CHECK(sol::object(opts["version"]).as<std::string>() == "13.2.0");
}

// --- platforms field parsing ---

TEST_CASE("manifest::load parses platforms on non-bundle package") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "local.apt@v1", source = "/fake/apt.lua", platforms = { "linux" } }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->identity == "local.apt@v1");
  REQUIRE(m->packages[0]->platforms.size() == 1);
  CHECK(m->packages[0]->platforms[0] == "linux");
}

TEST_CASE("manifest::load parses multiple platforms") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "local.ragel@v1", source = "/fake/ragel.lua",
        platforms = { "darwin", "linux" } }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  REQUIRE(m->packages[0]->platforms.size() == 2);
  CHECK(m->packages[0]->platforms[0] == "darwin");
  CHECK(m->packages[0]->platforms[1] == "linux");
}

TEST_CASE("manifest::load omitted platforms field yields empty vector") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "arm.gcc@v2", source = "/fake/r.lua" }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->platforms.empty());
}

TEST_CASE("manifest::load parses platforms on bundle package") {
  char const *script{ R"(
    -- @envy bin "tools"
    BUNDLES = {
      tc = { identity = "acme.tc@v1", source = "https://example.com/tc.tar.gz" }
    }
    PACKAGES = {
      { spec = "arm.gcc@v2", bundle = "tc", platforms = { "linux", "darwin-arm64" } }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->identity == "arm.gcc@v2");
  REQUIRE(m->packages[0]->platforms.size() == 2);
  CHECK(m->packages[0]->platforms[0] == "linux");
  CHECK(m->packages[0]->platforms[1] == "darwin-arm64");
}

TEST_CASE("manifest::load errors on non-string platforms entry") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "local.tool@v1", source = "/fake/tool.lua", platforms = { 42 } }
    }
  )" };

  CHECK_THROWS_WITH(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                    doctest::Contains("platforms must be a list of strings"));
}

TEST_CASE("manifest::load platforms on os-arch constraint") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "local.tool@v1", source = "/fake/tool.lua",
        platforms = { "darwin-arm64", "linux-x86_64" } }
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  REQUIRE(m->packages[0]->platforms.size() == 2);
  CHECK(m->packages[0]->platforms[0] == "darwin-arm64");
  CHECK(m->packages[0]->platforms[1] == "linux-x86_64");
}

TEST_CASE("manifest::load errors on non-table platforms value") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "local.tool@v1", source = "/fake/tool.lua", platforms = "linux" }
    }
  )" };

  CHECK_THROWS_WITH(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                    doctest::Contains("platforms must be a list of strings"));
}

// --- @envy sha256sums ---

TEST_CASE("parse_envy_meta extracts sha256sums") {
  auto meta{ envy::parse_envy_meta(R"(
-- @envy version "1.2.3"
-- @envy sha256sums "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08"
PACKAGES = {}
)") };

  REQUIRE(meta.sha256sums.has_value());
  CHECK(*meta.sha256sums ==
        "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08");
}

TEST_CASE("parse_envy_meta sha256sums absent by default") {
  auto meta{ envy::parse_envy_meta("-- @envy version \"1.2.3\"\nPACKAGES = {}\n") };
  CHECK_FALSE(meta.sha256sums.has_value());
}

TEST_CASE("parse_envy_meta rejects a malformed sha256sums pin") {
  // Fail loudly instead of storing a pin that can never match: a truncated or typo'd hash
  // would otherwise turn every bootstrap into an attestation failure at download time, far
  // from the manifest that caused it.
  CHECK_THROWS_AS(envy::parse_envy_meta("-- @envy version \"1.2.3\"\n"
                                        "-- @envy sha256sums \"deadbeef\"\n"),
                  std::runtime_error);
  CHECK_THROWS_AS(envy::parse_envy_meta("-- @envy version \"1.2.3\"\n"
                                        "-- @envy sha256sums \"\"\n"),
                  std::runtime_error);
  // 64 characters, but 'g' is not a hex digit.
  CHECK_THROWS_AS(envy::parse_envy_meta("-- @envy version \"1.2.3\"\n"
                                        "-- @envy sha256sums \"" +
                                        std::string(63, 'a') + "g\"\n"),
                  std::runtime_error);
}

TEST_CASE("parse_envy_meta rejects sha256sums without a pinned version") {
  // A sums pin names one release's checksum file. With the version resolved dynamically
  // the pin would describe a different release than the one downloaded, so verification
  // would fail confusingly or -- worse, if treated as optional -- be skipped silently.
  CHECK_THROWS_AS(envy::parse_envy_meta("-- @envy sha256sums \"" + std::string(64, 'a') +
                                        "\"\nPACKAGES = {}\n"),
                  std::runtime_error);
}

TEST_CASE("parse_envy_meta accepts an uppercase sha256sums pin") {
  // certutil and Get-FileHash both emit uppercase, so a hand-pasted pin often is.
  auto meta{ envy::parse_envy_meta(
      "-- @envy version \"1.2.3\"\n"
      "-- @envy sha256sums \"" +
      std::string(64, 'A') + "\"\n") };
  REQUIRE(meta.sha256sums.has_value());
  CHECK(*meta.sha256sums == std::string(64, 'A'));
}

TEST_CASE("parse_envy_meta accepts a mirror containing backslashes") {
  // A Windows `file://` or UNC mirror is a normal value. Enforcing the mirror character
  // set on read, rather than only at `envy init --mirror` where a user-supplied value
  // enters the manifest, rejected these and broke every manifest-aware command for such a
  // project: all 17 test_reexec cases failed on Windows.
  SUBCASE("raw path, as a Windows tool or user writes it") {
    // No escapes: every backslash is a byte of the value.
    auto meta{ envy::parse_envy_meta("-- @envy mirror \"file://C:\\Users\\me\\rel\"\n") };
    REQUIRE(meta.mirror.has_value());
    CHECK(*meta.mirror == "file://C:\\Users\\me\\rel");
  }

  SUBCASE("UNC share") {
    auto meta{ envy::parse_envy_meta("-- @envy mirror \"\\\\srv\\envy\"\n") };
    REQUIRE(meta.mirror.has_value());
    CHECK(*meta.mirror == "\\\\srv\\envy");
  }
}

// ============================================================================
// DEFAULT_SHELL global tests
// ============================================================================

namespace {

envy::default_shell_decl load_default_shell(std::string const &body) {
  auto m{ envy::manifest::load(("-- @envy bin \"tools\"\nPACKAGES = {}\n" + body).c_str(),
                               fs::path("/fake/envy.lua")) };
  return m->get_default_shell();
}

// The platform's own built-in, so a value-form case reads the same on either host.
constexpr char kNativeShell[]{
#if defined(_WIN32)
  "ENVY_SHELL.POWERSHELL"
#else
  "ENVY_SHELL.BASH"
#endif
};

constexpr envy::shell_choice kNativeChoice{
#if defined(_WIN32)
  envy::shell_choice::powershell
#else
  envy::shell_choice::bash
#endif
};

}  // namespace

TEST_CASE("DEFAULT_SHELL: absent yields an empty decl") {
  auto const decl{ load_default_shell("") };
  CHECK_FALSE(decl.is_function);
  CHECK_FALSE(decl.value.has_value());
  CHECK(decl.depends.empty());
}

TEST_CASE("DEFAULT_SHELL: an explicit nil is absent, not a malformed value") {
  auto const decl{ load_default_shell("DEFAULT_SHELL = nil") };
  CHECK_FALSE(decl.is_function);
  CHECK_FALSE(decl.value.has_value());
  CHECK(decl.depends.empty());
}

TEST_CASE("DEFAULT_SHELL: ENVY_SHELL constant resolves at load") {
  auto const decl{ load_default_shell(std::string{ "DEFAULT_SHELL = " } + kNativeShell) };
  CHECK_FALSE(decl.is_function);
  REQUIRE(decl.value.has_value());
  CHECK(std::get<envy::shell_choice>(*decl.value) == kNativeChoice);
}

TEST_CASE("DEFAULT_SHELL: a bare function is recorded, never called at load") {
  // The body errors: parsing that ran it would surface here instead of deferring.
  auto const decl{ load_default_shell(
      "DEFAULT_SHELL = function() error('must not run at load') end") };
  CHECK(decl.is_function);
  CHECK_FALSE(decl.value.has_value());
  CHECK(decl.depends.empty());
}

TEST_CASE("DEFAULT_SHELL: {DEPENDS, SHELL} records depends and defers the function") {
  auto const decl{ load_default_shell(R"(
DEFAULT_SHELL = {
  DEPENDS = { "py.python@v3", "tools.tcl@v1" },
  SHELL = function() error('must not run at load') end,
}
)") };
  CHECK(decl.is_function);
  CHECK_FALSE(decl.value.has_value());
  REQUIRE(decl.depends.size() == 2);
  CHECK(decl.depends[0] == "py.python@v3");
  CHECK(decl.depends[1] == "tools.tcl@v1");
}

TEST_CASE("DEFAULT_SHELL: SHELL alone may be a value form") {
  auto const decl{ load_default_shell(std::string{ "DEFAULT_SHELL = { SHELL = " } +
                                      kNativeShell + " }") };
  CHECK_FALSE(decl.is_function);
  CHECK(decl.depends.empty());
  REQUIRE(decl.value.has_value());
  CHECK(std::get<envy::shell_choice>(*decl.value) == kNativeChoice);
}

TEST_CASE("DEFAULT_SHELL: DEPENDS requires a function SHELL") {
  CHECK_THROWS_WITH_AS(
      load_default_shell(std::string{ "DEFAULT_SHELL = { DEPENDS = { 'py.python@v3' }, "
                                      "SHELL = " } +
                         kNativeShell + " }"),
      doctest::Contains("DEPENDS requires SHELL to be a function"),
      std::runtime_error);
}

TEST_CASE("DEFAULT_SHELL: DEPENDS must be a table") {
  CHECK_THROWS_WITH_AS(
      load_default_shell(
          "DEFAULT_SHELL = { DEPENDS = 'py.python@v3', SHELL = function() end }"),
      doctest::Contains("DEPENDS must be a table"),
      std::runtime_error);
}

TEST_CASE("DEFAULT_SHELL: DEPENDS entries must be non-empty strings") {
  CHECK_THROWS_WITH_AS(
      load_default_shell("DEFAULT_SHELL = { DEPENDS = { '' }, SHELL = function() end }"),
      doctest::Contains("DEPENDS[1] must be a non-empty string"),
      std::runtime_error);
  CHECK_THROWS_WITH_AS(
      load_default_shell("DEFAULT_SHELL = { DEPENDS = { 42 }, SHELL = function() end }"),
      doctest::Contains("DEPENDS[1] must be a non-empty string"),
      std::runtime_error);
}

TEST_CASE("DEFAULT_SHELL: a table without SHELL is still the custom-shell value form") {
#if !defined(_WIN32)
  auto const decl{ load_default_shell(
      "DEFAULT_SHELL = { inline = { '/bin/sh', '-c' } }") };
  CHECK_FALSE(decl.is_function);
  REQUIRE(decl.value.has_value());
  auto const &custom{ std::get<envy::custom_shell>(*decl.value) };
  auto const &inline_cfg{ std::get<envy::custom_shell_inline>(custom) };
  REQUIRE(inline_cfg.argv.size() == 2);
  CHECK(inline_cfg.argv[0] == "/bin/sh");
#endif
}

TEST_CASE("DEFAULT_SHELL: run_default_shell_fn evaluates the deferred function") {
  auto m{ envy::manifest::load(
      (std::string{ "-- @envy bin \"tools\"\nPACKAGES = {}\nDEFAULT_SHELL = function() "
                    "return " } +
       kNativeShell + " end")
          .c_str(),
      fs::path("/fake/envy.lua")) };

  REQUIRE(m->get_default_shell().is_function);
  CHECK(std::get<envy::shell_choice>(*m->run_default_shell_fn(nullptr).value) ==
        kNativeChoice);
}

TEST_CASE("DEFAULT_SHELL: a failing function reports the Lua error") {
  auto m{ envy::manifest::load(
      "-- @envy bin \"tools\"\nPACKAGES = {}\n"
      "DEFAULT_SHELL = function() error('boom') end",
      fs::path("/fake/envy.lua")) };

  CHECK_THROWS_WITH_AS(m->run_default_shell_fn(nullptr),
                       doctest::Contains("DEFAULT_SHELL function failed"),
                       std::runtime_error);
}

TEST_CASE("DEFAULT_SHELL: an os.getenv its function kept stops telling envy of reads") {
  auto const m{ envy::manifest::load(
      (std::string{ "-- @envy bin \"tools\"\nPACKAGES = {}\nlocal kept\n"
                    "DEFAULT_SHELL = function()\n  kept = kept or os.getenv\n"
                    "  kept('ENVY_TEST_KEPT')\n  return " } +
       kNativeShell + "\nend")
          .c_str(),
      fs::path("/fake/envy.lua")) };

  CHECK(m->run_default_shell_fn(nullptr).read_env ==
        std::set<std::string>{ "ENVY_TEST_KEPT" });
  CHECK(
      m->run_default_shell_fn(nullptr).read_env.empty());  // the first call's sets died
}

TEST_CASE("DEFAULT_SHELL: a shell's key is what __index answers for it, too") {
  auto const key{ [](std::string const &arg) {
    return envy::manifest::load(
               ("-- @envy bin \"tools\"\nPACKAGES = {}\nDEFAULT_SHELL = setmetatable({}, "
                "{ __index = { inline = { '/bin/sh', '" +
                arg + "' } } })")
                   .c_str(),
               fs::path("/fake/envy.lua"))
        ->get_default_shell()
        .key;
  } };
  CHECK(key("-c") == key("-c"));
  CHECK(key("-c") != key("-ec"));
}

// envy.subproject -------------------------------------------------------

namespace {

fs::path subproject_root() { return test_data_root() / "subproject"; }

// A superproject manifest runs from a string but must report a real path: a subproject
// anchors on its caller's chunk name, and the fixtures sit next to that path.
std::unique_ptr<envy::manifest> load_super(std::string const &body) {
  std::string const script{ "-- @envy bin \"tools\"\n" + body };
  return envy::manifest::load(script.c_str(), subproject_root() / "envy.lua");
}

envy::pkg_cfg const *find_pkg(envy::manifest const &m, std::string_view identity) {
  for (auto const *cfg : m.packages) {
    if (cfg->identity == identity) { return cfg; }
  }
  return nullptr;
}

fs::path local_path(envy::pkg_cfg const *cfg) {
  auto const *local{ std::get_if<envy::pkg_cfg::local_source>(&cfg->source) };
  REQUIRE(local != nullptr);
  return envy::util_canonical_path(local->file_path);
}

fs::path fixture_path(fs::path const &relative) {
  return envy::util_canonical_path(subproject_root() / relative);
}

}  // namespace

TEST_CASE("envy.subproject anchors relative sources on the subproject") {
  auto m{ load_super(R"(
    local sub = envy.subproject("sub")
    PACKAGES = envy.extend({ { spec = "root.tool@r1", source = "root_spec.lua" } },
                           sub.PACKAGES)
  )") };

  auto const *root_tool{ find_pkg(*m, "root.tool@r1") };
  REQUIRE(root_tool != nullptr);
  CHECK(local_path(root_tool) == fixture_path("root_spec.lua"));

  auto const *sub_tool{ find_pkg(*m, "sub.tool@r1") };
  REQUIRE(sub_tool != nullptr);
  CHECK(local_path(sub_tool) == fixture_path(fs::path{ "sub" } / "specs" / "tool.lua"));
}

TEST_CASE("envy.subproject refuses a manifest file path") {
  CHECK_THROWS_WITH_AS(
      load_super(R"(PACKAGES = envy.subproject("sub/envy.lua").PACKAGES)"),
      doctest::Contains("'sub/envy.lua' is not a directory"),
      std::runtime_error);
}

// -- entry-shape key sets and parse-error context --------------------------

TEST_CASE("manifest::load rejects an unknown key on a bundle package entry") {
  char const *script{ R"(
    -- @envy bin "tools"
    BUNDLES = { tc = { identity = "acme.tc@v1", source = "/bundles/tc" } }
    PACKAGES = { { spec = "arm.gcc@v2", bundle = "tc", sha256 = "abc" } }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("Package with 'bundle': unknown key 'sha256'"),
                       std::runtime_error);
}

TEST_CASE("manifest::load rejects source on a bundle package entry") {
  // Both fields name a payload, so the specific message wins; and since `source` is
  // never legal here, the allowed-key list the sweep prints must not offer it.
  char const *both{ R"(
    -- @envy bin "tools"
    BUNDLES = { tc = { identity = "acme.tc@v1", source = "/bundles/tc" } }
    PACKAGES = { { spec = "arm.gcc@v2", bundle = "tc", source = "/fake/r.lua" } }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(both, fs::path("/fake/envy.lua")),
                       doctest::Contains("cannot specify both 'source' and 'bundle'"),
                       std::runtime_error);

  char const *unknown{ R"(
    -- @envy bin "tools"
    BUNDLES = { tc = { identity = "acme.tc@v1", source = "/bundles/tc" } }
    PACKAGES = { { spec = "arm.gcc@v2", bundle = "tc", sha256 = "abc" } }
  )" };
  try {
    envy::manifest::load(unknown, fs::path("/fake/envy.lua"));
    CHECK_MESSAGE(false, "expected an unknown-key error");
  } catch (std::runtime_error const &e) {
    std::string const msg{ e.what() };
    CHECK(msg.find("allowed keys are") != std::string::npos);
    CHECK(msg.find("source") == std::string::npos);
  }
}

TEST_CASE("manifest::load rejects an unknown key on a BUNDLES declaration") {
  char const *script{ R"(
    -- @envy bin "tools"
    BUNDLES = { tc = { identity = "acme.tc@v1", source = "/bundles/tc", spec = "x@v1" } }
    PACKAGES = {}
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("Bundle declaration: unknown key 'spec'"),
                       std::runtime_error);
}

TEST_CASE("manifest::load prefixes a PACKAGES parse error with file and index") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "ok.one@v1", source = "/fake/one.lua" },
      { spec = "bad.two@v1" },
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("/fake/envy.lua: PACKAGES[2]: Spec must specify "
                                         "'source' field"),
                       std::runtime_error);
}

TEST_CASE("envy.subproject names the subproject manifest as the declarer") {
  // Provenance follows the file that wrote the entry: that is what a conflicting-source
  // message must name, and what keys a custom fetch. The project root is a property of
  // the run, taken from the resolved manifest rather than from here.
  auto m{ load_super(R"(PACKAGES = envy.subproject("sub").PACKAGES)") };

  auto const *sub_tool{ find_pkg(*m, "sub.tool@r1") };
  REQUIRE(sub_tool != nullptr);
  CHECK(sub_tool->declaring_file_path == subproject_root() / "sub" / "envy.lua");
}

TEST_CASE("envy.subproject resolves a subproject bundle alias with no root BUNDLES") {
  auto m{ load_super(R"(PACKAGES = envy.subproject("sub").PACKAGES)") };

  auto const *bundled{ find_pkg(*m, "sub.bundled@r1") };
  REQUIRE(bundled != nullptr);
  CHECK(bundled->bundle_identity == "sub.bundle@r1");
  REQUIRE(bundled->source_dependencies.size() == 1);

  auto const *bundle_src{ std::get_if<envy::pkg_cfg::bundle_source>(
      &bundled->source_dependencies[0]->source) };
  REQUIRE(bundle_src != nullptr);
  auto const *local{ std::get_if<envy::pkg_cfg::local_source>(&bundle_src->fetch_source) };
  REQUIRE(local != nullptr);
  CHECK(envy::util_canonical_path(local->file_path) ==
        fixture_path(fs::path{ "sub" } / "bundles" / "tools"));
}

TEST_CASE("envy.subproject tags stay out of a subproject entry's package key") {
  auto m{ load_super(R"(PACKAGES = envy.subproject("sub").PACKAGES)") };

  auto const *opt{ find_pkg(*m, "sub.opt@r1") };
  REQUIRE(opt != nullptr);
  CHECK(opt->format_key() == "sub.opt@r1{[\"version\"]=\"1.0\"}");
}

TEST_CASE("manifest::load errors on an unknown bundle alias, naming where it looked") {
  CHECK_THROWS_WITH_AS(
      load_super(R"(PACKAGES = { { spec = "a.b@r1", bundle = "missing" } })"),
      doctest::Contains("or of the manifest that declared it"),
      std::runtime_error);
}

TEST_CASE("envy.IS_SUBPROJECT is true in a subproject and false in the root") {
  auto m{ load_super(R"(
    PACKAGES = envy.extend({ { spec = "root.tool@r1", source = "root_spec.lua",
                               options = { sub = envy.IS_SUBPROJECT } } },
                           envy.subproject("sub").PACKAGES)
  )") };

  CHECK(find_pkg(*m, "sub.standalone@r1") == nullptr);
  auto const *root_tool{ find_pkg(*m, "root.tool@r1") };
  REQUIRE(root_tool != nullptr);
  CHECK(root_tool->serialized_options == R"({["sub"]=false})");
}

TEST_CASE("a manifest loaded on its own is no subproject") {
  auto m{ envy::manifest::load(subproject_root() / "sub" / "envy.lua") };
  auto const *standalone{ find_pkg(*m, "sub.standalone@r1") };
  REQUIRE(standalone != nullptr);
  CHECK(standalone->serialized_options == R"({["sub"]=false})");
}

TEST_CASE("a subproject sees its own directory as envy.PROJECT_ROOT") {
  auto m{ load_super(R"(
    local sub = envy.subproject("sub")
    PACKAGES = {
      { spec = "seen.sub@r1", source = sub.ROOT_SEEN .. "/seen.lua" },
      { spec = "seen.root@r1", source = envy.PROJECT_ROOT .. "/seen.lua" },
    }
  )") };

  auto const *sub_seen{ find_pkg(*m, "seen.sub@r1") };
  REQUIRE(sub_seen != nullptr);
  CHECK(local_path(sub_seen) == fixture_path(fs::path{ "sub" } / "seen.lua"));

  auto const *root_seen{ find_pkg(*m, "seen.root@r1") };
  REQUIRE(root_seen != nullptr);
  CHECK(local_path(root_seen) == fixture_path("seen.lua"));
}

TEST_CASE("a subproject's table carries its PROJECT_ROOT") {
  // A spec the subproject hosts but never declares: reachable only through its root.
  auto m{ load_super(R"(
    local sub = envy.subproject("sub")
    PACKAGES = {
      { spec = "sub.hosted@r1", source = sub.PROJECT_ROOT .. "/specs/hosted.lua" },
    }
  )") };

  auto const *hosted{ find_pkg(*m, "sub.hosted@r1") };
  REQUIRE(hosted != nullptr);
  CHECK(local_path(hosted) == fixture_path(fs::path{ "sub" } / "specs" / "hosted.lua"));
}

TEST_CASE("a subproject's function sees its envy when the superproject calls it") {
  auto m{ load_super(R"(PACKAGES = { envy.subproject("sub").probe() })") };

  auto const *probe{ find_pkg(*m, "sub.probe@r1") };
  REQUIRE(probe != nullptr);
  CHECK(local_path(probe) == fixture_path(fs::path{ "sub" } / "specs" / "probe.lua"));
  CHECK(probe->serialized_options == R"({["sub"]=true})");
}

TEST_CASE("a nested subproject sees its own PROJECT_ROOT") {
  auto m{ load_super(R"(
    local n = envy.subproject("nested")
    PACKAGES = {
      { spec = "n.seen@r1", source = n.ROOT_SEEN .. "/a.lua" },
      { spec = "n.field@r1", source = n.PROJECT_ROOT .. "/b.lua" },
      { spec = "sub.seen@r1", source = n.SUB_ROOT_SEEN .. "/c.lua" },
      { spec = "sub.field@r1", source = n.SUB_FIELD .. "/d.lua" },
    }
  )") };

  CHECK(find_pkg(*m, "sub.standalone@r1") == nullptr);  // nested twice, still a subproject
  for (auto const &[identity, expected] :
       { std::pair{ "n.seen@r1", fs::path{ "nested" } / "a.lua" },
         std::pair{ "n.field@r1", fs::path{ "nested" } / "b.lua" },
         std::pair{ "sub.seen@r1", fs::path{ "sub" } / "c.lua" },
         std::pair{ "sub.field@r1", fs::path{ "sub" } / "d.lua" } }) {
    auto const *cfg{ find_pkg(*m, identity) };
    REQUIRE(cfg != nullptr);
    CHECK(local_path(cfg) == fixture_path(expected));
  }
}

TEST_CASE("envy.subproject refuses a subproject that assigns PROJECT_ROOT") {
  try {
    load_super(R"(PACKAGES = envy.subproject("reserved").PACKAGES)");
    CHECK_MESSAGE(false, "expected a reserved-name error");
  } catch (std::runtime_error const &e) {
    std::string const msg{ e.what() };
    CHECK(msg.find("assigns PROJECT_ROOT") != std::string::npos);
    CHECK(msg.find(fixture_path(fs::path{ "reserved" } / "envy.lua").string()) !=
          std::string::npos);
  }
}

TEST_CASE("COMMANDS: absent is empty; each form parses, sorted by name") {
  CHECK(load_super("PACKAGES = {}")->commands.empty());
  CHECK(load_super("PACKAGES = {}\nCOMMANDS = {}")->commands.empty());
  auto const m{ load_super(R"(
    PACKAGES = { { spec = "local.gn@r1", source = "gn.lua" },
                 { spec = "local.ninja@r1", source = "ninja.lua" } }
    COMMANDS = {
      sh = "{{ninja}} -C out \"$@\"",
      argv = { "{{gn}}", "--root={{{{x}}}}" },
      fn = function(args) return { "{{gn}}" } end,
      gn = { install = { "local.ninja", "ninja", "gn" }, platforms = { "linux" } },
      env = { run = { "x" }, env = { B = "{{gn}}", A = "1" }, cwd = "sub", install = true },
      off = { install = false, run = { "y" } },
    })") };
  REQUIRE(m->commands.size() == 6);
  std::vector<std::string> names;
  for (auto const &c : m->commands) { names.push_back(c.name); }
  CHECK(names == std::vector<std::string>{ "argv", "env", "fn", "gn", "off", "sh" });

  CHECK(std::get<std::vector<std::string>>(m->find_command("argv")->run) ==
        std::vector<std::string>{ "{{gn}}", "--root={{{{x}}}}" });
  CHECK(std::holds_alternative<std::monostate>(m->find_command("argv")->install));
  CHECK(
      std::holds_alternative<envy::project_command::function>(m->find_command("fn")->run));
  CHECK(std::get<std::string>(m->find_command("sh")->run) == "{{ninja}} -C out \"$@\"");

  auto const *gn{ m->find_command("gn") };
  CHECK(std::holds_alternative<envy::project_command::product>(gn->run));
  CHECK(std::get<std::vector<std::string>>(gn->install) ==  // deduplicated, in order
        std::vector<std::string>{ "local.ninja", "ninja", "gn" });
  CHECK(gn->platforms == std::vector<std::string>{ "linux" });

  auto const *env{ m->find_command("env") };
  CHECK(std::holds_alternative<envy::project_command::install_all>(env->install));
  CHECK(env->env == std::vector<std::pair<std::string, std::string>>{ { "A", "1" },
                                                                      { "B", "{{gn}}" } });
  CHECK(env->cwd == "sub");
  CHECK(std::holds_alternative<std::monostate>(m->find_command("off")->install));
  CHECK(m->find_command("missing") == nullptr);
}

TEST_CASE("COMMANDS: a function's result is checked as an argv; args reach it") {
  auto const m{ load_super(R"(
    PACKAGES = {}
    COMMANDS = {
      pick = function(args) return { "{{gn}}", args[1] == "-v" and "-d" or "-q" } end,
      bare = { run = function(args) return { "x", #args .. "" } end },
      bad = function() return { 1 } end,
      empty = function() return {} end,
      boom = function() error("nope") end,
    })") };
  CHECK(m->call_command_fn("pick", { "-v", "x" }) ==
        std::vector<std::string>{ "{{gn}}", "-d" });  // a prefix: the args follow it
  CHECK(m->call_command_fn("bare", { "1", "2" }) == std::vector<std::string>{ "x", "2" });
  CHECK_THROWS_WITH(m->call_command_fn("bad", {}),
                    doctest::Contains("COMMANDS[\"bad\"].run's result must be a list"));
  CHECK_THROWS_WITH(m->call_command_fn("empty", {}),
                    doctest::Contains("must be a non-empty list starting with a program"));
  CHECK_THROWS_WITH(m->call_command_fn("boom", {}), doctest::Contains("nope"));
}

TEST_CASE("COMMANDS: malformed entries are refused, naming the entry") {
  for (auto const &[value, why] :
       std::initializer_list<std::pair<char const *, char const *>>{
           { R"({ "gn" })", "must map bin-dir names to commands" },
           { R"("gn")", "must map bin-dir names to commands" },
           { R"({ ["a/b"] = { "x" } })", "names a path" },
           { R"({ ["x.exe"] = { "x" } })", "ends in '.exe'" },
           { R"({ envy = { "x" } })", "the launcher's name" },
           { R"({ x = {} })", "is empty" },
           { R"({ x = 42 })", "must be a list, a function or a script" },
           { R"({ x = "" })", "is an empty script" },
           { R"({ x = { "" } })", "starting with a program" },
           { R"({ x = { "a", 1 } })", "must be a list of strings" },
           { R"({ x = { "{{a" } })", "COMMANDS[\"x\"] unterminated '{{' in '{{a'" },
           { R"({ x = { run = { "a" }, shell = "sh" } })", "unknown field 'shell'" },
           { R"({ x = { "a", run = { "a" } } })", "a list entry beside its fields" },
           { R"({ x = { install = "gn" } })",
             "must be true or a list of package queries" },
           { R"({ x = { install = { "nothing" } } })", "query 'nothing' not found" },
           { R"({ x = { env = { ["1A"] = "v" } } })", "is not a valid variable name" },
           { R"({ x = { env = { envy_x = "v" } } })", "reserved for envy" },
           { R"({ x = { env = { A = 1 } } })", "must map variable names to strings" },
           { R"({ x = { cwd = "" } })", "must be a directory" },
           { R"({ x = { platforms = "linux" } })", "must be a list of strings" },
           { R"({ x = { run = { "a" }, platforms = { "Windows" } } })",
             "COMMANDS[\"x\"].platforms: unknown platform 'Windows'" },
           { R"({ x = { run = { "a" }, platforms = { "posix" } } })",
             "'posix' is @envy platforms' word" },
           { R"({ x = { run = { "a" }, platforms = { "all" } } })",
             "leave platforms out" },
           { R"({ x = { run = { "a" }, platforms = { "linux-x64" } } })",
             "unknown platform 'linux-x64'" },
       }) {
    CAPTURE(value);
    CHECK_THROWS_WITH(load_super(std::string{ "PACKAGES = {}\nCOMMANDS = " } + value),
                      doctest::Contains(why));
  }
}

TEST_CASE("COMMANDS: only the root's counts; it takes any part of a sub's") {
  CHECK(load_super(R"(local s = envy.subproject("commands")
                      PACKAGES = {})")
            ->commands.empty());
  auto const m{ load_super(R"(local a = envy.subproject("commands")
                              local b = envy.subproject("commands_b")
                              COMMANDS = { gn = a.COMMANDS.gn, ninja = b.COMMANDS.ninja }
                              PACKAGES = {})") };
  REQUIRE(m->commands.size() == 2);
  CHECK(std::get<std::vector<std::string>>(m->find_command("gn")->run) ==
        std::vector<std::string>{ "{{gn}}", "--root=." });
  CHECK(std::holds_alternative<std::string>(m->find_command("ninja")->run));
  CHECK(m->find_command("siso") == nullptr);
}

TEST_CASE("COMMANDS: the root takes a sub's whole table, then edits it") {
  auto const m{ load_super(R"(local fwc = envy.subproject("commands")
                              COMMANDS = fwc.COMMANDS
                              COMMANDS.siso.install = false
                              COMMANDS.cmake = { install = true }
                              PACKAGES = {})") };
  REQUIRE(m->commands.size() == 3);
  CHECK(m->commands[0].name == "cmake");
  CHECK(
      std::holds_alternative<envy::project_command::install_all>(m->commands[0].install));
  CHECK(m->commands[1].name == "gn");
  CHECK(m->commands[2].name == "siso");
  CHECK(std::holds_alternative<std::monostate>(m->commands[2].install));
}

TEST_CASE("COMMANDS: a sub's are never parsed until the root takes them") {
  CHECK(load_super(R"(local s = envy.subproject("commands_bad")
                      PACKAGES = {})")
            ->commands.empty());
  CHECK_THROWS_WITH(load_super(R"(COMMANDS = envy.subproject("commands_bad").COMMANDS
                                  PACKAGES = {})"),
                    doctest::Contains("COMMANDS[\"a/b\"]: the name names a path"));
}

TEST_CASE("COMMANDS: more malformed entries, each refused naming the entry") {
  for (auto const &[value, why] :
       std::initializer_list<std::pair<char const *, char const *>>{
           { R"({ x = { run = true } })",
             "COMMANDS[\"x\"].run must be a list, a function or a script" },
           { R"({ x = "{{a" })", "COMMANDS[\"x\"] unterminated '{{' in '{{a'" },
           { R"({ x = { "a", nil, "b" } })", "COMMANDS[\"x\"] must not have holes" },
           { R"({ x = { run = { "a", n = "b" } } })",
             "COMMANDS[\"x\"].run must be a list of strings" },
           { R"({ x = { install = { "" } } })",
             "COMMANDS[\"x\"].install must be true or a list of package queries" },
           { R"({ x = { install = { 1 } } })",
             "COMMANDS[\"x\"].install must be true or a list of package queries" },
           { R"({ x = { install = 1 } })",
             "COMMANDS[\"x\"].install must be true or a list of package queries" },
           { R"({ x = { env = "A=1" } })",
             "COMMANDS[\"x\"].env must map variable names to strings" },
           { R"({ x = { env = { "v" } } })",
             "COMMANDS[\"x\"].env must map variable names to strings" },
           { R"({ x = { env = { ENVY_ROOT = "v" } } })",
             "COMMANDS[\"x\"].env.ENVY_ROOT: names starting with ENVY_ are reserved" },
           { R"({ x = { env = { ENVY_ = "v" } } })", "reserved for envy" },
           { R"({ x = { env = { ["A-B"] = "v" } } })", "env.A-B is not a valid variable" },
           { R"({ x = { env = { A = "{{b" } } })",
             "COMMANDS[\"x\"].env.A unterminated '{{' in '{{b'" },
           { R"({ x = { cwd = 1 } })", "COMMANDS[\"x\"].cwd must be a directory" },
           { R"({ x = { cwd = { "sub" } } })", "COMMANDS[\"x\"].cwd must be a directory" },
           { R"({ x = { platforms = { "linux-" } } })", "unknown platform 'linux-'" },
           { R"({ x = { platforms = { "-arm64" } } })", "unknown platform '-arm64'" },
           { R"({ x = { platforms = { "linux-arm64-v8" } } })",
             "unknown platform 'linux-arm64-v8'" },
           { R"({ x = { platforms = { "macos" } } })",
             "unknown platform 'macos'; one is darwin, linux or windows, optionally with "
             "-x86_64 or -arm64" },
           { R"({ x = { platforms = { os = "linux" } } })",
             "COMMANDS[\"x\"].platforms must be a list; it has the key 'os'" },
           { R"({ x = { platforms = { "linux", 1 } } })",
             "COMMANDS[\"x\"].platforms must be a list of strings" },
           { R"({ ["a:b"] = { "x" } })", "a character Windows file names forbid" },
           { R"({ bash = { "x" } })", "COMMANDS[\"bash\"]: the name is bash" },
           { "{ [\"caf\xC3\xA9\"] = { \"x\" } }", "contains shell-unsafe character" },
           { R"({ [1] = { "x" }, y = { "x" } })", "not list them" },
       }) {
    CAPTURE(value);
    CHECK_THROWS_WITH(load_super(std::string{ "PACKAGES = {}\nCOMMANDS = " } + value),
                      doctest::Contains(why));
  }
  // The manifest's own path leads every message: a subproject's entry the root took
  // is the root's to fix.
  std::string const exact{ envy::util_path_to_utf8(subproject_root() / "envy.lua") +
                           ": COMMANDS[\"x\"] is an empty script" };
  CHECK_THROWS_WITH(load_super("PACKAGES = {}\nCOMMANDS = { x = \"\" }"), exact.c_str());
  CHECK_THROWS_WITH(
      load_super("PACKAGES = {}\nCOMMANDS = 1"),
      doctest::Contains("COMMANDS must map bin-dir names to commands, e.g. "
                        "COMMANDS = { fmt = \"{{clang-format}} -i src/*.c\" }"));
}

TEST_CASE("COMMANDS: what each field accepts at its edges") {
  auto const m{ load_super(R"(
    PACKAGES = {}
    COMMANDS = {
      p = { run = { "a" }, platforms = { "darwin-arm64", "linux-x86_64", "windows-arm64",
                                         "windows", "darwin-x86_64", "linux-arm64" } },
      every = { run = { "a" }, platforms = {} },
      none = { run = { "a" }, install = {} },
      env = { run = { "a" }, env = { ENVY = "1", ENVYX = "2", MY_ENVY_X = "3", _ = "4" } },
      esc = { "{{{{x}}}}", "--y={{{{z}}}}" },
    })") };
  CHECK(m->find_command("p")->platforms == std::vector<std::string>{ "darwin-arm64",
                                                                     "linux-x86_64",
                                                                     "windows-arm64",
                                                                     "windows",
                                                                     "darwin-x86_64",
                                                                     "linux-arm64" });
  CHECK(m->find_command("every")->platforms.empty());  // every platform
  // An empty query list installs nothing first: the closure alone.
  CHECK(std::holds_alternative<std::monostate>(m->find_command("none")->install));
  CHECK(m->find_command("env")->env.size() == 4);  // only ENVY_ is reserved
  CHECK(std::get<std::vector<std::string>>(m->find_command("esc")->run) ==
        std::vector<std::string>{ "{{{{x}}}}",
                                  "--y={{{{z}}}}" });  // escapes kept as written
}

TEST_CASE("COMMANDS: an install query matches on any platform, once, or fails at load") {
#ifdef _WIN32
  char const *const other{ "linux" };
#else
  char const *const other{ "windows" };
#endif
  std::string const packages{ std::string{ R"(PACKAGES = {
      { spec = "local.tool@v1", source = "t1.lua" },
      { spec = "local.tool@v2", source = "t2.lua" },
      { spec = "local.other@r1", source = "o.lua", platforms = { ")" } +
                              other + R"(" } } }
)" };
  auto const m{ load_super(
      packages + R"(COMMANDS = { x = { install = { "other", "local.tool@v1" } } })") };
  CHECK(std::get<std::vector<std::string>>(m->find_command("x")->install) ==
        std::vector<std::string>{ "other", "local.tool@v1" });
  CHECK_THROWS_WITH(
      load_super(packages + R"(COMMANDS = { x = { install = { "local.tool" } } })"),
      doctest::Contains("COMMANDS[\"x\"].install: query 'local.tool' is ambiguous: "
                        "local.tool@v1, local.tool@v2"));
}

TEST_CASE("COMMANDS: an install query names one package per platform") {
  auto const load{ [](char const *linux_entries) {
    return load_super(std::string{ R"(PACKAGES = {
      { spec = "local.tool@v1", source = "t.lua", platforms = { "darwin" } },
      { spec = "local.tool@v2", source = "t.lua", platforms = { "windows" } },
)" } + linux_entries + R"(}
COMMANDS = { x = { install = { "tool" } } })");
  } };
  CHECK_NOTHROW(
      load(R"({ spec = "local.tool@v2", source = "t.lua", platforms = { "linux" } })"));
  CHECK_THROWS_WITH(load(R"(
      { spec = "local.tool@v2", source = "t.lua", platforms = { "linux" } },
      { spec = "local.tool@v1", source = "t.lua", platforms = { "linux-arm64" } })"),
                    doctest::Contains("COMMANDS[\"x\"].install: query 'tool' is "
                                      "ambiguous: local.tool@v1, local.tool@v2"));
}

TEST_CASE("COMMANDS: argv and texts are what a run renders and scans") {
  auto const m{ load_super(R"(
    PACKAGES = {}
    COMMANDS = {
      prod = { install = true, env = { B = "{{b}}", A = "a" } },
      list = { run = { "{{x}}", "-y" }, env = { E = "{{e}}" } },
      fn = { run = function() return { "unused" } end, env = { F = "{{f}}" } },
      sh = { run = "{{s}} \"$@\"", env = { G = "g" } },
    })") };
  using strings = std::vector<std::string>;
  strings const fn_argv{ "{{from-fn}}", "--z" };
  auto const &prod{ *m->find_command("prod") };
  CHECK(envy::project_command_argv(prod, fn_argv) == strings{ "{{prod}}" });
  CHECK(envy::project_command_texts(prod, fn_argv) == strings{ "{{prod}}", "a", "{{b}}" });
  auto const &list{ *m->find_command("list") };
  CHECK(envy::project_command_argv(list, fn_argv) == strings{ "{{x}}", "-y" });
  CHECK(envy::project_command_texts(list, fn_argv) == strings{ "{{x}}", "-y", "{{e}}" });
  auto const &fn{ *m->find_command("fn") };
  CHECK(envy::project_command_argv(fn, fn_argv) == fn_argv);
  CHECK(envy::project_command_argv(fn, {}).empty());  // install's check: not yet known
  CHECK(envy::project_command_texts(fn, fn_argv) ==
        strings{ "{{from-fn}}", "--z", "{{f}}" });
  auto const &sh{ *m->find_command("sh") };
  CHECK(envy::project_command_argv(sh, fn_argv).empty());
  CHECK(envy::project_command_texts(sh, fn_argv) == strings{ "{{s}} \"$@\"", "g" });
}

TEST_CASE("COMMANDS: a run function is read back live and called with a fresh copy") {
  auto const m{ load_super(R"(
    PACKAGES = {}
    COMMANDS = {
      drop = function() COMMANDS.gone = nil return { "x" } end,
      gone = function() return { "y" } end,
      grow = function(args) args[#args + 1] = "!" return { "n", tostring(#args) } end,
      torn = function() return { "{{a" } end,
      holes = function() return { "a", nil, "b" } end,
    })") };
  CHECK(m->call_command_fn("gone", {}) == std::vector<std::string>{ "y" });
  CHECK(m->call_command_fn("drop", {}) == std::vector<std::string>{ "x" });
  CHECK_THROWS_WITH(m->call_command_fn("gone", {}),
                    "COMMANDS[\"gone\"]: its run function is gone from COMMANDS");
  CHECK_THROWS_WITH(m->call_command_fn("nope", {}),
                    "COMMANDS[\"nope\"]: its run function is gone from COMMANDS");
  CHECK(m->call_command_fn("grow", { "a" }) == std::vector<std::string>{ "n", "2" });
  CHECK(m->call_command_fn("grow", { "a" }) == std::vector<std::string>{ "n", "2" });
  CHECK_THROWS_WITH(
      m->call_command_fn("torn", {}),
      doctest::Contains("COMMANDS[\"torn\"].run's result unterminated '{{'"));
  CHECK_THROWS_WITH(
      m->call_command_fn("holes", {}),
      doctest::Contains("COMMANDS[\"holes\"].run's result must not have holes"));
}

TEST_CASE("COMMANDS: run functions called from many threads share one Lua state safely") {
  auto const m{ load_super(R"(
    PACKAGES = {}
    COMMANDS = { echo = function(args)
      local out = { "echo" }
      for i = 1, #args do out[#out + 1] = args[i] .. "!" end
      return out
    end })") };
  std::vector<std::thread> threads;
  std::atomic<int> wrong{ 0 };
  for (int t{ 0 }; t < 8; ++t) {
    threads.emplace_back([&, t] {
      for (int i{ 0 }; i < 200; ++i) {
        std::string const a{ std::to_string(t) }, b{ std::to_string(i) };
        if (m->call_command_fn("echo", { a, b }) !=
            std::vector<std::string>{ "echo", a + "!", b + "!" }) {
          ++wrong;
        }
      }
    });
  }
  for (auto &t : threads) { t.join(); }
  CHECK(wrong == 0);
}

TEST_CASE("inputs_digest: the root's bytes, then each subproject's path and bytes") {
  fs::path const a{ test_data_root() / "digest" / "a" / "envy.lua" };
  fs::path const b{ test_data_root() / "digest" / "b" / "envy.lua" };
  auto const digest{ [](char const *script, fs::path const &at) {
    return envy::manifest::load(script, at)->inputs_digest;
  } };
  char const *const alone{ "-- @envy bin \"tools\"\nPACKAGES = {}\n" };
  char const *const with_sub{
    "-- @envy bin \"tools\"\nlocal s = envy.subproject(\"sub\")\nPACKAGES = {}\n"
  };

  std::string const root_only{ digest(alone, a) };
  CHECK(root_only.size() == 64);
  CHECK(root_only.find_first_not_of("0123456789abcdef") == std::string::npos);
  CHECK(digest(alone, a) == root_only);  // reproducible
  CHECK(digest("-- @envy bin \"tools\"\nPACKAGES = {}\n-- edited\n", a) != root_only);
  CHECK(digest(alone, b) == root_only);  // the root's own path is not an input

  // a/sub and b/sub hold the same bytes: only their paths differ.
  REQUIRE(envy::util_load_file(a.parent_path() / "sub" / "envy.lua") ==
          envy::util_load_file(b.parent_path() / "sub" / "envy.lua"));
  std::string const sub_a{ digest(with_sub, a) };
  CHECK(sub_a != digest(with_sub, b));
  CHECK(sub_a == digest(with_sub, a));
}

TEST_CASE("envy_meta_bin_dir: the canonical bin dir, or empty") {
  fs::path const root{ test_data_root() };
  envy::envy_meta meta;
  CHECK(envy::envy_meta_bin_dir(root, meta).empty());  // no '@envy bin'
  meta.bin = "no-such-bin-dir";
  CHECK(envy::envy_meta_bin_dir(root, meta).empty());  // not created yet
  meta.bin = "subproject/../subproject";
  CHECK(envy::envy_meta_bin_dir(root, meta) == fs::canonical(root / "subproject"));
}

TEST_CASE("envy.lua declares COMMANDS and every field an entry takes") {
  // What `envy init` hands an editor: a field the parser takes but the types omit is
  // flagged in every manifest that uses it.
  fs::path types{ "src/resources/envy.lua" };
  if (!fs::exists(types)) { types = test_data_root() / "../../src/resources/envy.lua"; }
  auto const bytes{ envy::util_load_file(types) };
  std::string const text{ bytes.begin(), bytes.end() };
  CHECK(text.find("\nCOMMANDS = nil\n") != std::string::npos);
  CHECK(text.find("---@type table<string, envy.command>|nil\nCOMMANDS") !=
        std::string::npos);
  for (char const *field : { "run?: envy.command_run",
                             "install?: boolean|string[]",
                             "env?: table<string, string>",
                             "cwd?: string",
                             "platforms?: string[]" }) {
    CAPTURE(field);
    CHECK(text.find(field) != std::string::npos);
  }
  CHECK(text.find("---@alias envy.command_run string[]|string|fun(args: string[]): "
                  "string[]") != std::string::npos);
}

TEST_CASE("PACKAGES platforms are checked names too, bundle or not") {
  for (
      auto const &[entry, why] :
      std::initializer_list<std::pair<char const *, char const *>>{
          { R"({ spec = "local.t@v1", source = "t.lua", platforms = { "macos" } })",
            "platforms: unknown platform 'macos'" },
          { R"({ spec = "local.t@v1", source = "t.lua", platforms = { "posix" } })",
            "'posix' is @envy platforms' word: list darwin and linux" },
          { R"({ spec = "local.t@v1", source = "t.lua", platforms = { "all" } })",
            "for all of them, leave platforms out" },
          { R"({ spec = "local.t@v1", source = "t.lua", platforms = { os = "linux" } })",
            "platforms must be a list; it has the key 'os'" },
          { R"({ spec = "local.t@v1", source = "t.lua", platforms = { "linux", nil, "darwin" } })",
            "platforms must not have holes: [2] is nil" },
          { R"({ spec = "arm.gcc@v2", bundle = "tc", platforms = { "Linux" } })",
            "platforms: unknown platform 'Linux'" },
      }) {
    CAPTURE(entry);
    CHECK_THROWS_WITH(
        envy::manifest::load((std::string{ "-- @envy bin \"tools\"\nBUNDLES = { tc = { "
                                           "identity = \"acme.tc@v1\", source = "
                                           "\"https://example.com/tc.tar.gz\" } }\n"
                                           "PACKAGES = { " } +
                              entry + " }\n")
                                 .c_str(),
                             fs::path("/fake/envy.lua")),
        doctest::Contains(why));
  }
}

TEST_CASE("a superproject copying a subproject's globals keeps its own envy") {
  auto m{ load_super(R"(
    for k, v in pairs(envy.subproject("sub")) do _ENV[k] = v end
    PACKAGES = { { spec = "root.tool@r1", source = envy.PROJECT_ROOT .. "/seen.lua",
                   options = { sub = envy.IS_SUBPROJECT } } }
  )") };

  auto const *root_tool{ find_pkg(*m, "root.tool@r1") };
  REQUIRE(root_tool != nullptr);
  CHECK(local_path(root_tool) == fixture_path("seen.lua"));
  CHECK(root_tool->serialized_options == R"({["sub"]=false})");
}

TEST_CASE("a subproject re-exporting a nested one wholesale keeps its own root") {
  auto m{ load_super(R"(
    local r = envy.subproject("reexport")
    PACKAGES = {
      { spec = "r.field@r1", source = r.PROJECT_ROOT .. "/a.lua" },
      { spec = "r.seen@r1", source = r.ROOT_SEEN_HERE .. "/b.lua" },
    }
  )") };

  auto const *field{ find_pkg(*m, "r.field@r1") };
  REQUIRE(field != nullptr);
  CHECK(local_path(field) == fixture_path(fs::path{ "reexport" } / "a.lua"));
  auto const *seen{ find_pkg(*m, "r.seen@r1") };
  REQUIRE(seen != nullptr);
  CHECK(local_path(seen) == fixture_path(fs::path{ "reexport" } / "b.lua"));
}

TEST_CASE("one subproject reached twice in a run is no cycle") {
  auto m{ load_super(R"(
    PACKAGES = envy.extend(envy.subproject("nested").PACKAGES,
                           envy.subproject("sub").PACKAGES)
  )") };
  CHECK(find_pkg(*m, "nested.tool@r1") != nullptr);
  CHECK(find_pkg(*m, "sub.tool@r1") != nullptr);
}

TEST_CASE("envy.subproject keeps a nested subproject's own anchor") {
  auto m{ load_super(R"(PACKAGES = envy.subproject("nested").PACKAGES)") };

  auto const *nested_tool{ find_pkg(*m, "nested.tool@r1") };
  REQUIRE(nested_tool != nullptr);
  CHECK(local_path(nested_tool) == fixture_path(fs::path{ "nested" } / "nested_spec.lua"));

  auto const *sub_tool{ find_pkg(*m, "sub.tool@r1") };
  REQUIRE(sub_tool != nullptr);
  CHECK(local_path(sub_tool) == fixture_path(fs::path{ "sub" } / "specs" / "tool.lua"));
}

TEST_CASE("envy.subproject never stamps the superproject's own declarations") {
  // The sandbox reads globals through __index, so a subproject that assigns no PACKAGES
  // or BUNDLES must not resolve to -- and get tagged with -- the superproject's.
  auto m{ load_super(R"(
    BUNDLES = { tools = { identity = "root.bundle@r1", source = "bundles/tools" } }
    PACKAGES = {
      { spec = "root.tool@r1", source = "root_spec.lua" },
      { spec = "root.bundled@r1", bundle = "tools" },
    }
    PACKAGE_DEPOTS = envy.subproject("depots_only").PACKAGE_DEPOTS
  )") };

  auto const *root_tool{ find_pkg(*m, "root.tool@r1") };
  REQUIRE(root_tool != nullptr);
  CHECK(local_path(root_tool) == fixture_path("root_spec.lua"));

  auto const *bundled{ find_pkg(*m, "root.bundled@r1") };
  REQUIRE(bundled != nullptr);
  REQUIRE(bundled->source_dependencies.size() == 1);
  auto const *bundle_src{ std::get_if<envy::pkg_cfg::bundle_source>(
      &bundled->source_dependencies[0]->source) };
  REQUIRE(bundle_src != nullptr);
  auto const *local{ std::get_if<envy::pkg_cfg::local_source>(&bundle_src->fetch_source) };
  REQUIRE(local != nullptr);
  CHECK(envy::util_canonical_path(local->file_path) ==
        fixture_path(fs::path{ "bundles" } / "tools"));
}

TEST_CASE("a superproject merges its own PACKAGE_DEPOTS with two subprojects'") {
  auto m{ load_super(R"(
    PACKAGES = {}
    PACKAGE_DEPOTS = envy.extend({ "https://root.invalid/index.txt" },
                                 envy.subproject("depots_only").PACKAGE_DEPOTS,
                                 envy.subproject("depots_fetch").PACKAGE_DEPOTS)
  )") };

  REQUIRE(m->package_depots.size() == 3);
  CHECK(std::get<envy::manifest::depot_uri>(m->package_depots[0]).url ==
        "https://root.invalid/index.txt");
  CHECK(std::get<envy::manifest::depot_uri>(m->package_depots[1]).url ==
        "https://depot.invalid/index.txt");

  auto const &fn{ std::get<envy::manifest::depot_fetch_fn>(m->package_depots[2]) };
  auto const result{
    m->run_depot_fetch(fn.lua_index, nullptr, fs::path("/fake/tmp"), {})
  };
  auto const *text{ std::get_if<std::string>(&result) };
  REQUIRE(text);
  CHECK(*text == "depots_fetch|true|" +  // the subproject's own globals and envy
                     envy::util_normalized_path(fixture_path("depots_fetch")));
}

TEST_CASE("envy.subproject works from a manifest path with no directory component") {
  std::string const script{ "-- @envy bin \"tools\"\nPACKAGES = envy.subproject(\"" +
                            (subproject_root() / "sub").generic_string() +
                            "\").PACKAGES" };

  auto m{ envy::manifest::load(script.c_str(), fs::path{ "envy.lua" }) };

  CHECK(find_pkg(*m, "sub.tool@r1") != nullptr);
}

TEST_CASE("envy.subproject rejects a subproject cycle, listing the chain") {
  try {
    load_super(R"(PACKAGES = envy.subproject("cycle_a").PACKAGES)");
    CHECK_MESSAGE(false, "expected a cycle error");
  } catch (std::runtime_error const &e) {
    std::string const msg{ e.what() };
    CHECK(msg.find("subproject cycle") != std::string::npos);
    CHECK(msg.find("cycle_a") != std::string::npos);
    CHECK(msg.find("cycle_b") != std::string::npos);
  }
}

TEST_CASE("envy.subproject names both the argument and the resolved path when absent") {
  CHECK_THROWS_WITH_AS(load_super(R"(PACKAGES = envy.subproject("nope").PACKAGES)"),
                       doctest::Contains("'nope' not found (resolved to "),
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(load_super(R"(PACKAGES = envy.subproject("..").PACKAGES)"),
                       doctest::Contains("'..' not found (resolved to "),
                       std::runtime_error);  // a directory, but no envy.lua in it
}

TEST_CASE("envy.subproject refuses a directory named envy.lua") {
  CHECK_THROWS_WITH_AS(load_super(R"(PACKAGES = envy.subproject("dirmanifest").PACKAGES)"),
                       doctest::Contains("envy.subproject: 'dirmanifest' not found"),
                       std::runtime_error);
}

TEST_CASE("envy.subproject errors when a subproject requires a newer envy") {
  std::string const script{
    "-- @envy bin \"tools\"\n-- @envy version \"1.0.0\"\n"
    "PACKAGES = envy.subproject(\"version_newer\").PACKAGES"
  };

  CHECK_THROWS_WITH_AS(
      envy::manifest::load(script.c_str(), subproject_root() / "envy.lua"),
      doctest::Contains("requires envy 9.9.9, but the root manifest pins 1.0.0"),
      std::runtime_error);
}

TEST_CASE("envy.subproject accepts a subproject pinning an older envy") {
  std::string const script{
    "-- @envy bin \"tools\"\n-- @envy version \"1.0.0\"\n"
    "PACKAGES = envy.subproject(\"version_older\").PACKAGES"
  };

  auto m{ envy::manifest::load(script.c_str(), subproject_root() / "envy.lua") };

  auto const *tool{ find_pkg(*m, "old.tool@r1") };
  REQUIRE(tool != nullptr);
  CHECK(local_path(tool) ==
        fixture_path(fs::path{ "version_older" } / "specs" / "tool.lua"));
}

TEST_CASE("manifest::load parses the vendor field's three forms") {
  char const *script{ R"(
    -- @envy bin "tools"
    VENDOR_ROOT = "third_party"
    PACKAGES = {
      { spec = "a.one@v1",   source = "/fake/r.lua", vendor = true },
      { spec = "b.two@v1",   source = "/fake/r.lua", vendor = "deps/two" },
      { spec = "c.three@v1", source = "/fake/r.lua", vendor = false },
      { spec = "d.four@v1",  source = "/fake/r.lua" },
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 4);
  REQUIRE(m->packages[0]->vendor.has_value());
  CHECK(m->packages[0]->vendor->empty());  // engaged but empty: derive a name
  REQUIRE(m->packages[1]->vendor.has_value());
  CHECK(*m->packages[1]->vendor == "deps/two");
  CHECK_FALSE(m->packages[2]->vendor.has_value());  // false reads as not vendored
  CHECK_FALSE(m->packages[3]->vendor.has_value());
  CHECK(*m->vendor_root == "third_party");
}

TEST_CASE("manifest::load defaults a vendored package to syncing") {
  char const *script{ R"(
    -- @envy bin "tools"
    VENDOR_ROOT = "third_party"
    PACKAGES = { { spec = "a.one@v1", source = "/fake/r.lua", vendor = true } }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };
  REQUIRE(m->packages.size() == 1);
  CHECK_FALSE(m->packages[0]->vendor_auto_sync.has_value());  // unset means sync
}

TEST_CASE("manifest::load reads the vendor table's path like the string form") {
  // { path = "x" } and "x" are the same request spelled two ways.
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "a.one@v1", source = "/fake/r.lua", vendor = { path = "deps/one" } },
      { spec = "b.two@v1", source = "/fake/r.lua", vendor = "deps/one" },
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };
  REQUIRE(m->packages.size() == 2);
  CHECK(m->packages[0]->vendor == m->packages[1]->vendor);
  CHECK(*m->packages[0]->vendor == "deps/one");
  CHECK_FALSE(m->packages[0]->vendor_auto_sync.has_value());
}

TEST_CASE("manifest::load reads auto_sync from the vendor table, both ways") {
  char const *script{ R"(
    -- @envy bin "tools"
    VENDOR_ROOT = "third_party"
    PACKAGES = {
      { spec = "a.one@v1", source = "/fake/r.lua", vendor = { auto_sync = false } },
      { spec = "b.two@v1", source = "/fake/r.lua", vendor = { auto_sync = true } },
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 2);
  REQUIRE(m->packages[0]->vendor_auto_sync.has_value());
  CHECK_FALSE(*m->packages[0]->vendor_auto_sync);
  REQUIRE(m->packages[1]->vendor_auto_sync.has_value());
  CHECK(*m->packages[1]->vendor_auto_sync);
}

TEST_CASE("manifest::load reads a vendor table holding both keys") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "a.one@v1", source = "/fake/r.lua",
        vendor = { path = "tools/gcc", auto_sync = false } },
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };
  REQUIRE(m->packages.size() == 1);
  CHECK(*m->packages[0]->vendor == "tools/gcc");
  REQUIRE(m->packages[0]->vendor_auto_sync.has_value());
  CHECK_FALSE(*m->packages[0]->vendor_auto_sync);
}

// -- envy.loadenv_bundle ---------------------------------------------------

namespace {

// A 'local.' bundle is read in situ: no cache needed, and nothing written.
std::string local_bundle_manifest(std::string const &call, std::string const &packages) {
  auto const root{
    (fs::current_path() / "test_data" / "bundles" / "local-bundle").generic_string()
  };
  return "-- @envy bin \"tools\"\n"
         "BUNDLES = { tools = { identity = \"local.tools@r1\", source = \"" +
         root + "\" } }\n" + call + "\n" + packages + "\n";
}

}  // namespace

TEST_CASE("manifest::load builds PACKAGES from a helper in a bundle") {
  auto const script{ local_bundle_manifest(
      "local gh = envy.loadenv_bundle(\"tools\", \"lib.entries\")",
      "PACKAGES = { gh.entry(\"one\"), gh.entry(\"two\") }") };

  auto m{ envy::manifest::load(script.c_str(), fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 2);
  CHECK(m->packages[0]->identity == "local.generic@r1");
  CHECK(*m->packages[0]->bundle_identity == "local.tools@r1");
  CHECK(m->packages[1]->identity == "local.generic@r1");
}

TEST_CASE("manifest::load tells a bundled module which bundle it came from") {
  auto const script{ local_bundle_manifest(
      "local m = envy.loadenv_bundle(\"tools\", \"lib.from_bundle\")",
      "PACKAGES = { m.entry() }") };

  auto m{ envy::manifest::load(script.c_str(), fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(*m->packages[0]->bundle_identity == "local.tools@r1");  // alias round-tripped
  std::string const &opts{ m->packages[0]->serialized_options };
  CHECK(opts.find(R"(["identity"]="local.tools@r1")") != std::string::npos);
  CHECK(opts.find(R"(["alias"]="tools")") != std::string::npos);
  CHECK(opts.find(R"(["root_tail"]="local-bundle")") != std::string::npos);
}

TEST_CASE("ENVY_BUNDLE is not one of the globals a module hands back") {
  // It falls through to the sandbox, so it is readable but never the module's own key --
  // a raw one would ride into `options`, putting an absolute path in the cache key.
  auto const script{ local_bundle_manifest(
      "local m = envy.loadenv_bundle(\"tools\", \"lib.globals_mod\")",
      "PACKAGES = { { spec = \"local.generic@r1\", bundle = \"tools\", options = m } }") };

  auto m{ envy::manifest::load(script.c_str(), fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->serialized_options ==
        R"({["BUNDLE_SEEN"]="local.tools@r1",["NAME"]="globals-mod"})");
}

TEST_CASE("a bundled module reads the manifest's own globals") {
  auto const script{ local_bundle_manifest(
      "VENDOR_ROOT = \"third_party\"\n"
      "local m = envy.loadenv_bundle(\"tools\", \"lib.reads_global\")",
      "PACKAGES = { m.entry() }") };

  auto m{ envy::manifest::load(script.c_str(), fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->serialized_options == R"({["seen"]="third_party"})");
}

TEST_CASE("a bundled module reads a subproject's globals and envy") {
  // A subproject assigns into its sandbox; _G alone would leave VENDOR_ROOT nil.
  auto m{ load_super(
      "local deps = envy.subproject(\"bundle_globals\")\n"
      "VENDOR_ROOT = deps.VENDOR_ROOT\n"
      "PACKAGES = deps.PACKAGES") };

  auto const *generic{ find_pkg(*m, "local.generic@r1") };
  REQUIRE(generic != nullptr);
  CHECK(generic->serialized_options == R"({["seen"]="third_party"})");

  auto const *probe{ find_pkg(*m, "local.envy_probe@r1") };
  REQUIRE(probe != nullptr);
  CHECK(probe->serialized_options == R"({["sub"]=true})");
  CHECK(local_path(probe) == fixture_path(fs::path{ "bundle_globals" } / "probe.lua"));
}

TEST_CASE("envy.loadenv reads the globals and envy of the subproject that called it") {
  auto m{ load_super(
      "local deps = envy.subproject(\"loadenv_globals\")\n"
      "VENDOR_ROOT = deps.VENDOR_ROOT\n"
      "PACKAGES = deps.PACKAGES") };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->serialized_options == R"({["seen"]="third_party"})");
  CHECK(local_path(m->packages[0]) ==
        fixture_path(fs::path{ "loadenv_globals" } / "r.lua"));
}

TEST_CASE("envy.loadenv out of a bundled module resolves no bundle of its own") {
  // The sibling's globals come from the module that loaded it; its ENVY_BUNDLE does not.
  auto const script{ local_bundle_manifest(
      "local m = envy.loadenv_bundle(\"tools\", \"lib.loads_sibling\")",
      "PACKAGES = { m.entry() }") };

  auto m{ envy::manifest::load(script.c_str(), fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(m->packages[0]->serialized_options == R"({["bundle"]="<nil>",["outer"]="outer"})");
}

TEST_CASE("manifest::load keeps an empty bundle alias, rather than dropping it") {
  auto const root{
    (fs::current_path() / "test_data" / "bundles" / "local-bundle").generic_string()
  };
  auto const script{
    "-- @envy bin \"tools\"\n"
    "BUNDLES = { [\"\"] = { identity = \"local.tools@r1\", source = \"" +
    root +
    "\" } }\n"
    "local m = envy.loadenv_bundle(\"\", \"lib.from_bundle\")\n"
    "PACKAGES = { m.entry() }\n"
  };

  auto m{ envy::manifest::load(script.c_str(), fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 1);
  CHECK(*m->packages[0]->bundle_identity == "local.tools@r1");
  CHECK(m->packages[0]->serialized_options.find(R"(["alias"]="")") != std::string::npos);
}

TEST_CASE("manifest::load names the alias envy.loadenv_bundle could not find") {
  auto const script{ local_bundle_manifest(
      "local gh = envy.loadenv_bundle(\"nope\", \"lib.entries\")",
      "PACKAGES = {}") };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script.c_str(), fs::path("/fake/envy.lua")),
                       doctest::Contains("no bundle alias 'nope'"),
                       std::runtime_error);
}

TEST_CASE("manifest::load refuses a module path that is not dot syntax") {
  auto const script{ local_bundle_manifest(
      "local gh = envy.loadenv_bundle(\"tools\", \"lib/entries\")",
      "PACKAGES = {}") };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script.c_str(), fs::path("/fake/envy.lua")),
                       doctest::Contains("not path separators"),
                       std::runtime_error);
}

TEST_CASE("manifest::load says so when envy.loadenv_bundle has no cache to fetch into") {
  // A 'local.' bundle needs no cache; every other shape does.
  char const *script{ R"(
    -- @envy bin "tools"
    BUNDLES = { tools = { identity = "acme.tools@r1",
                          source = "https://example.com/tools.tar.gz" } }
    local gh = envy.loadenv_bundle("tools", "lib.entries")
    PACKAGES = {}
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("loaded without a cache"),
                       std::runtime_error);
}

TEST_CASE("manifest::load refuses a custom-fetch bundle at manifest scope") {
  char const *script{ R"(
    -- @envy bin "tools"
    BUNDLES = { tools = { identity = "acme.tools@r1",
                          source = { fetch = function(tmp_dir) end } } }
    local gh = envy.loadenv_bundle("tools", "lib.entries")
    PACKAGES = {}
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("uses a custom fetch"),
                       std::runtime_error);
}

TEST_CASE("manifest::load parses vendor on a bundle package entry") {
  // `vendor` reads the same beside a `bundle` as it does beside a `source`.
  char const *script{ R"(
    -- @envy bin "tools"
    VENDOR_ROOT = "third_party"
    BUNDLES = { tc = { identity = "acme.tc@v1", source = "/bundles/tc" } }
    PACKAGES = {
      { spec = "a.one@v1",   bundle = "tc", vendor = "vendor/one" },
      { spec = "b.two@v1",   bundle = "tc", vendor = true },
      { spec = "c.three@v1", bundle = "tc", vendor = { path = "vendor/three",
                                                       auto_sync = false } },
      { spec = "d.four@v1",  bundle = "tc" },
    }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };

  REQUIRE(m->packages.size() == 4);
  CHECK(*m->packages[0]->vendor == "vendor/one");
  REQUIRE(m->packages[1]->vendor.has_value());
  CHECK(m->packages[1]->vendor->empty());  // engaged but empty: derive a name
  CHECK(*m->packages[2]->vendor == "vendor/three");
  REQUIRE(m->packages[2]->vendor_auto_sync.has_value());
  CHECK_FALSE(*m->packages[2]->vendor_auto_sync);
  CHECK_FALSE(m->packages[3]->vendor.has_value());
}

TEST_CASE("manifest::load reads an empty vendor table as vendor = true") {
  // No path is a derived name, and no auto_sync is the default; that is `vendor = true`.
  char const *script{ R"(
    -- @envy bin "tools"
    VENDOR_ROOT = "third_party"
    PACKAGES = { { spec = "a.one@v1", source = "/fake/r.lua", vendor = {} } }
  )" };

  auto m{ envy::manifest::load(script, fs::path("/fake/envy.lua")) };
  REQUIRE(m->packages.size() == 1);
  REQUIRE(m->packages[0]->vendor.has_value());
  CHECK(m->packages[0]->vendor->empty());  // empty means derive
  CHECK_FALSE(m->packages[0]->vendor_auto_sync.has_value());
}

TEST_CASE("manifest::load rejects an unknown key in the vendor table") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "a.one@v1", source = "/fake/r.lua", vendor = { pat = "deps/one" } },
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("pat"),
                       std::runtime_error);
}

TEST_CASE("manifest::load rejects vendor_overwrite, the key this replaced") {
  char const *script{ R"(
    -- @envy bin "tools"
    VENDOR_ROOT = "third_party"
    PACKAGES = {
      { spec = "a.one@v1", source = "/fake/r.lua", vendor = true,
        vendor_overwrite = false },
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("vendor_overwrite"),
                       std::runtime_error);
}

TEST_CASE("manifest::load rejects a non-boolean vendor auto_sync") {
  char const *script{ R"(
    -- @envy bin "tools"
    VENDOR_ROOT = "third_party"
    PACKAGES = {
      { spec = "a.one@v1", source = "/fake/r.lua", vendor = { auto_sync = "yes" } },
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("boolean"),
                       std::runtime_error);
}

TEST_CASE("manifest::load rejects a non-string vendor path") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "a.one@v1", source = "/fake/r.lua", vendor = { path = 42 } },
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("string"),
                       std::runtime_error);
}

TEST_CASE("manifest::load rejects an empty vendor table path") {
  // Distinct from an absent path, which derives: writing path = "" asked for nothing.
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = {
      { spec = "a.one@v1", source = "/fake/r.lua", vendor = { path = "" } },
    }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("empty"),
                       std::runtime_error);
}

TEST_CASE("manifest::load rejects a vendor value that is neither bool, string nor table") {
  char const *script{ R"(
    -- @envy bin "tools"
    PACKAGES = { { spec = "a.one@v1", source = "/fake/r.lua", vendor = 42 } }
  )" };

  CHECK_THROWS_WITH_AS(envy::manifest::load(script, fs::path("/fake/envy.lua")),
                       doctest::Contains("vendor"),
                       std::runtime_error);
}

TEST_CASE("manifest::load refuses a list with a hole or a named key") {
  // `#` may stop at any hole, so whatever sits past one would silently not install.
  for (auto const &[body, why] :
       std::initializer_list<std::pair<char const *, char const *>>{
           { "PACKAGES = { A, nil, C, nil, nil }",
             "PACKAGES must not have holes: [2] is nil" },
           { "PACKAGES = { A, [3] = C }", "PACKAGES must not have holes: [2] is nil" },
           { "PACKAGES = { A, extra = C }", "PACKAGES must be a list" },
           { "A.setup = { 'one', nil, 'two', nil, nil } PACKAGES = { A }",
             "setup must not have holes: [2] is nil" },
           { "PACKAGES = {} PACKAGE_DEPOTS = { 'file:///a', nil, 'file:///b', nil, nil }",
             "PACKAGE_DEPOTS must not have holes: [2] is nil" },
           { "PACKAGES = {} PACKAGE_DEPOTS = { { FETCH = function() end, "
             "DEPENDS = { 'a.b@v1', nil, 'a.c@v1', nil, nil } } }",
             "DEPENDS must not have holes: [2] is nil" },
       }) {
    CAPTURE(body);
    std::string const script{ std::string{ "-- @envy bin \"tools\"\n"
                                           "local A = { spec = 'local.a@v1', source = "
                                           "'/fake/a.lua' }\n"
                                           "local C = { spec = 'local.c@v1', source = "
                                           "'/fake/c.lua' }\n" } +
                              body };
    CHECK_THROWS_WITH_AS(envy::manifest::load(script.c_str(), fs::path("/fake/envy.lua")),
                         doctest::Contains(why),
                         std::runtime_error);
  }
}

TEST_CASE("manifest::load takes a conditional entry that is nil at the end") {
  auto const m{ envy::manifest::load(R"(-- @envy bin "tools"
PACKAGES = { { spec = "local.a@v1", source = "/fake/a.lua" }, nil, nil }
)",
                                     fs::path("/fake/envy.lua")) };
  CHECK(m->packages.size() == 1);
}

TEST_CASE("manifest::load refuses non-table options on a bundle entry") {
  CHECK_THROWS_WITH_AS(envy::manifest::load(R"(-- @envy bin "tools"
BUNDLES = { b = { identity = "acme.b@v1", source = "/fake/b" } }
PACKAGES = { { spec = "acme.x@v1", bundle = "b", options = "debug" } }
)",
                                            fs::path("/fake/envy.lua")),
                       doctest::Contains("'options' field must be table"),
                       std::runtime_error);
}

TEST_CASE("parse_envy_meta names a byte order mark instead of a missing directive") {
  CHECK_THROWS_WITH_AS(
      envy::parse_envy_meta("\xEF\xBB\xBF-- @envy bin \"tools\"\n", fs::path("envy.lua")),
      doctest::Contains("byte order mark"),
      std::runtime_error);
}
