#include "shell.h"

#include "doctest.h"

#include <filesystem>
#include <string>
#include <vector>

namespace envy {

namespace {

// Never written: an inline shell takes the script as an argument, POSIX's as `-c`'s.
std::filesystem::path const kNoScriptDir{ "no-such-dir/commands" };

}  // namespace

TEST_CASE("shell_command_for: an inline shell takes the script, then the caller's args") {
  custom_shell_inline const py{ .argv = { "python3", "-c" } };
  auto const cmd{
    shell_command_for(py, "import sys", "tool", { "a", "", "b c" }, kNoScriptDir, {})
  };
  CHECK(cmd.argv ==
        std::vector<std::string>{ "python3", "-c", "import sys", "a", "", "b c" });
  CHECK(cmd.env.empty());
  CHECK_FALSE(std::filesystem::exists(kNoScriptDir));
}

#ifndef _WIN32
TEST_CASE("shell_command_for: sh and bash run -e -c the script, named $0, args as $@") {
  auto const sh{ shell_command_for(shell_choice::sh,
                                   "echo \"$0\"",
                                   "tool",
                                   { "a", "" },
                                   kNoScriptDir,
                                   {}) };
  CHECK(sh.argv ==
        std::vector<std::string>{ "/bin/sh", "-e", "-c", "echo \"$0\"", "tool", "a", "" });
  CHECK(sh.env.empty());

  auto const bash{
    shell_command_for(shell_choice::bash, "s", "fmt", {}, kNoScriptDir, {})
  };
  REQUIRE(bash.argv.size() >= 4);
  CHECK(std::vector<std::string>{ bash.argv.end() - 4, bash.argv.end() } ==
        std::vector<std::string>{ "-e", "-c", "s", "fmt" });
  CHECK((bash.argv.front().find("bash") != std::string::npos ||
         bash.argv.front() == "/usr/bin/env"));
  CHECK_FALSE(std::filesystem::exists(kNoScriptDir));
}
#endif

#ifdef _WIN32
TEST_CASE(
    "shell_command_for: PowerShell refuses an environment already setting its args") {
  shell_env_t const one{ { "PATH", "p" }, { "envy_command_args0", "x" } };
  CHECK_THROWS_WITH(
      shell_command_for(shell_choice::powershell, "s", "fmt", {}, kNoScriptDir, one),
      "COMMANDS[\"fmt\"]: the environment already sets envy_command_args0, which envy "
      "reserves to pass a PowerShell command its args; unset it");
  shell_env_t const two{ { "ENVY_COMMAND_ARGS7", "x" },
                         { "ENVY_COMMAND_ARGS", "n" },
                         { "ENVY_COMMAND_ARGSX", "n" },
                         { "ENVY_COMMAND_ARGS12", "x" } };
  CHECK_THROWS_WITH(
      shell_command_for(shell_choice::powershell, "s", "fmt", {}, kNoScriptDir, two),
      "COMMANDS[\"fmt\"]: the environment already sets ENVY_COMMAND_ARGS12, "
      "ENVY_COMMAND_ARGS7, which envy reserves to pass a PowerShell command its args; "
      "unset them");
  CHECK_FALSE(std::filesystem::exists(kNoScriptDir));
}
#endif

}  // namespace envy
