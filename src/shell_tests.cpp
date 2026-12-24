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

TEST_CASE("shell_cmd_script: every whole line is checked, and no part of a longer one") {
  // {} marks where the check goes, {1} one that can only end with 1. Nothing may precede
  // it: `set X=v ` keeps the space.
  char const *const kScripts[]{
    "echo a{}\nset X=v{}\n",
    "\n  \n:label\n  :: note\nREM note\n@rem\nremove.exe{}\nexit /b 3\n",
    "if exist x (\n  echo a{}\n) else (\n  if 1==1 echo b{}\n)\necho c{}\n",
    "if exist x (\n  echo a{}\n) else echo b{}\n",
    "for %%i in (1 2) do (\n  echo %%i{}\n)\n",
    "for %%i in (\n  1\n  2\n) do echo %%i{}\necho c{}\n",
    "for %%i IN (\n  1\n  2) do (\n  echo %%i{}\n)\n",
    "(\n  echo begin (\n  echo a{}\n) > out.txt\n",
    "for %%i in (1 2\n  3) do echo %%i{}\necho c{}\n",
    "rem which to look in (\necho a{}\n",
    "if exist x (\n  echo a{}\n) & tool.exe{}\n(\n  echo \"&\"{}\n) > out.txt\n",
    "tool.exe --a ^\n  --b ^\n  rem{}\necho c{}\n",
    "exit\nEXIT /B 1\n@exit/b 1\nif errorlevel 1 exit /b %errorlevel%\n",
    "a.exe || exit /b 2\na.exe || (echo bad 2>&1 & exit /b 2)\nif x==y (exit 1)\n",
    "for %%i in (1 2) do if exist %%i exit /b 1\nif x==y (exit 1) else exit /b 2\n",
    "cmd /c exit 7{}\nif exist x cmd /c exit 7{}\nexit-now.exe{}\necho \"& exit\"{}\n",
    "if x==y (exit 1) else a.exe{1}\na.exe || (exit /b 2) > out.txt{1}\n",
    "if exist x (\n  exit /b 1\n) > out.txt 2>&1\necho a^& exit{}\n",
    "echo a^^{}\necho a^({}\necho \"^\"{}\necho \"(\"{}\necho it's 5\"\n",
  };
  for (std::string const marked : kScripts) {
    CAPTURE(marked);
    std::string plain, unchecked{ "@echo off\r\n" };
    std::string checked{ shell_cmd_script("", true) };
    for (std::size_t i{ 0 }; i < marked.size(); ++i) {
      if (marked.compare(i, 2, "{}") == 0) {
        checked += "|| goto :__envy_failed";
        ++i;
        continue;
      }
      if (marked.compare(i, 3, "{1}") == 0) {
        checked += "|| exit /b 1";
        i += 2;
        continue;
      }
      std::string const native{ marked[i] == '\n' ? "\r\n" : std::string{ marked[i] } };
      plain += marked[i];
      unchecked += native;
      checked += native;
    }
    CHECK(shell_cmd_script(plain, true) == checked);
    CHECK(shell_cmd_script(plain, false) == unchecked);
    CHECK(shell_cmd_script(unchecked.substr(11), true) == checked);  // CRLF in, too
  }
  CHECK(shell_cmd_script("echo a", true) ==
        "@echo off\r\ngoto :__envy_script\r\n:__envy_failed\r\n"
        "@exit /b %errorlevel%\r\n:__envy_script\r\n"
        "echo a|| goto :__envy_failed\r\n");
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
