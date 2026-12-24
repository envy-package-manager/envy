#if defined(_WIN32)
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
#include "doctest.h"
#include "platform.h"
#include "shell.h"

namespace fs = std::filesystem;

static std::vector<std::string> run_collect(
    std::string_view script,
    envy::shell_choice shell = envy::shell_choice::powershell,
    std::optional<fs::path> cwd = std::nullopt,
    envy::shell_env_t env = envy::shell_getenv()) {
  std::vector<std::string> lines;
  envy::shell_run_cfg inv{ .on_output_line =
                               [&](std::string_view line) { lines.emplace_back(line); },
                           .cwd = std::move(cwd),
                           .env = std::move(env),
                           .shell = shell };
  auto const result{ envy::shell_run(script, inv) };
  REQUIRE(result.exit_code == 0);
  REQUIRE(!result.signal.has_value());
  return lines;
}

TEST_CASE("shell_parse_choice Windows defaults to powershell") {
  CHECK(envy::shell_parse_choice(std::nullopt) == envy::shell_choice::powershell);
  CHECK(envy::shell_parse_choice(std::string_view("")) == envy::shell_choice::powershell);
}

TEST_CASE("shell_parse_choice Windows accepts explicit shells") {
  CHECK(envy::shell_parse_choice("powershell") == envy::shell_choice::powershell);
  CHECK(envy::shell_parse_choice("cmd") == envy::shell_choice::cmd);
}

TEST_CASE("shell_parse_choice Windows rejects invalid shells") {
  CHECK_THROWS_AS(envy::shell_parse_choice("bash"), std::invalid_argument);
}

TEST_CASE("shell_run powershell executes multiple lines") {
  auto lines{ run_collect("Write-Output 'first'\nWrite-Output 'second'") };
  REQUIRE(lines.size() == 2);
  CHECK(lines[0] == "first");
  CHECK(lines[1] == "second");
}

TEST_CASE("shell_run exposes custom environment variables (powershell)") {
  auto env{ envy::shell_getenv() };
  env["ENVY_SHELL_TEST"] = "ok";
  auto lines{ run_collect("Write-Output $env:ENVY_SHELL_TEST",
                          envy::shell_choice::powershell,
                          std::nullopt,
                          std::move(env)) };
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "ok");
}

TEST_CASE("shell_run executes with empty environment (powershell)") {
  auto lines =
      run_collect("if ($env:FOO) { Write-Output $env:FOO } else { Write-Output 'blank' }",
                  envy::shell_choice::powershell,
                  std::nullopt,
                  envy::shell_env_t{});
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "blank");
}

TEST_CASE("shell_run child inherits no handle beyond stdio") {
  // An inheritable pipe models another worker's in-flight download (#401). After the
  // parent closes its write end, the pipe stays open only if the child inherited a copy.
  SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
  HANDLE read_end{ nullptr };
  HANDLE write_end{ nullptr };
  REQUIRE(::CreatePipe(&read_end, &write_end, &sa, 0));

  std::optional<bool> broken;
  envy::shell_run_cfg inv{
    .on_output_line =
        [&](std::string_view line) {
          if (line != "ready" || broken) { return; }
          ::CloseHandle(write_end);
          write_end = nullptr;
          DWORD avail{ 0 };
          broken = !::PeekNamedPipe(read_end, nullptr, 0, nullptr, &avail, nullptr) &&
                   ::GetLastError() == ERROR_BROKEN_PIPE;
        },
    .env = envy::shell_getenv(),
    .shell = envy::shell_choice::cmd
  };
  // ping -n 2 keeps the child alive about a second after "ready", past the check.
  auto const result{ envy::shell_run("@echo off\necho ready\nping -n 2 127.0.0.1 > nul",
                                     inv) };
  if (write_end) { ::CloseHandle(write_end); }
  ::CloseHandle(read_end);

  CHECK(result.exit_code == 0);
  REQUIRE(broken.has_value());
  CHECK(*broken);
}

TEST_CASE("shell_run supports cmd shell option") {
  auto lines{ run_collect("@echo off\necho first", envy::shell_choice::cmd) };
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "first");
}

TEST_CASE("shell_run respects working directory (powershell)") {
  auto tmp_dir{ fs::temp_directory_path() / "envy-shell-test" };
  fs::create_directories(tmp_dir);
  struct dir_cleanup {
    fs::path path;
    ~dir_cleanup() {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
  } cleanup{ tmp_dir };
  auto lines{ run_collect("Get-Location | Select-Object -ExpandProperty Path",
                          envy::shell_choice::powershell,
                          tmp_dir) };
  REQUIRE(lines.size() == 1);
  auto actual{ fs::weakly_canonical(fs::path{ lines[0] }) };
  auto expected{ fs::weakly_canonical(tmp_dir) };
  CHECK(actual == expected);
}

TEST_CASE("shell_run surfaces non-zero exit codes (powershell)") {
  envy::shell_run_cfg inv{ .on_output_line = [](std::string_view) {},
                           .cwd = std::nullopt,
                           .env = envy::shell_getenv(),
                           .shell = envy::shell_choice::powershell };
  auto const result{ envy::shell_run("exit 7", inv) };
  CHECK(result.exit_code == 7);
  CHECK(!result.signal.has_value());
}

TEST_CASE("shell_run handles callback exceptions (powershell)") {
  envy::shell_run_cfg inv{ .on_output_line =
                               [](std::string_view) { throw std::runtime_error("test"); },
                           .cwd = std::nullopt,
                           .env = envy::shell_getenv(),
                           .shell = envy::shell_choice::powershell };
  CHECK_THROWS_AS(envy::shell_run("Write-Output 'hi'", inv), std::runtime_error);
}

TEST_CASE("shell_run powershell exits on first error (fail-fast)") {
  std::vector<std::string> lines;
  envy::shell_run_cfg inv{ .on_output_line =
                               [&](std::string_view line) { lines.emplace_back(line); },
                           .cwd = std::nullopt,
                           .env = envy::shell_getenv(),
                           .shell = envy::shell_choice::powershell };
  // cmd.exe /c "exit 1" returns exit code 1, subsequent command should NOT run
  auto const result{ envy::shell_run(
      "Write-Output 'before'\ncmd.exe /c \"exit 1\"\nWrite-Output 'after'",
      inv) };
  CHECK(result.exit_code == 1);
  REQUIRE(lines.size() >= 1);
  CHECK(lines[0] == "before");
  // "after" should NOT appear because fail-fast should stop execution
  for (auto const &line : lines) { CHECK(line != "after"); }
}

TEST_CASE("shell_run powershell fails on nonexistent command") {
  std::vector<std::string> lines;
  envy::shell_run_cfg inv{ .on_output_line =
                               [&](std::string_view line) { lines.emplace_back(line); },
                           .cwd = std::nullopt,
                           .env = envy::shell_getenv(),
                           .shell = envy::shell_choice::powershell };
  // A path, not a bare name: PowerShell searches PATH and its modules twice for an unknown
  // bare name (30s on the arm64 runner); a missing path fails the same way at once.
  auto const result{ envy::shell_run(
      "Write-Output 'before'\n.\\nonexistent_command_xyz_12345\nWrite-Output 'after'",
      inv) };
  CHECK(result.exit_code != 0);
  // "after" should NOT appear because fail-fast should stop execution
  for (auto const &line : lines) { CHECK(line != "after"); }
}

TEST_CASE("shell_run cmd exits on first error (fail-fast)") {
  std::vector<std::string> lines;
  envy::shell_run_cfg inv{ .on_output_line =
                               [&](std::string_view line) { lines.emplace_back(line); },
                           .cwd = std::nullopt,
                           .env = envy::shell_getenv(),
                           .shell = envy::shell_choice::cmd };
  // exit /b 1 should fail, subsequent command should NOT run
  auto const result{ envy::shell_run("echo before\nexit /b 1\necho after", inv) };
  CHECK(result.exit_code == 1);
  REQUIRE(lines.size() >= 1);
  CHECK(lines[0] == "before");
  // "after" should NOT appear
  for (auto const &line : lines) { CHECK(line != "after"); }
}

TEST_CASE("shell_run cmd fails on nonexistent command") {
  std::vector<std::string> lines;
  envy::shell_run_cfg inv{ .on_output_line =
                               [&](std::string_view line) { lines.emplace_back(line); },
                           .cwd = std::nullopt,
                           .env = envy::shell_getenv(),
                           .shell = envy::shell_choice::cmd };
  // Nonexistent command should fail, subsequent command should NOT run
  auto const result{
    envy::shell_run("echo before\nnonexistent_command_xyz_12345\necho after", inv)
  };
  CHECK(result.exit_code != 0);
  REQUIRE(lines.size() >= 1);
  CHECK(lines[0] == "before");
  // "after" should NOT appear
  for (auto const &line : lines) { CHECK(line != "after"); }
}

TEST_CASE("shell_run cmd runs blocks, lists and continuations as a batch file does") {
  std::vector<std::string> lines;
  envy::shell_run_cfg const inv{
    .on_output_line = [&](std::string_view line) { lines.emplace_back(line); },
    .env = envy::shell_getenv(),
    .shell = envy::shell_choice::cmd
  };
  auto const run{ [&](char const *script) {
    lines.clear();
    return envy::shell_run(script, inv).exit_code;
  } };
  auto const expect{ [&](std::vector<std::string> const &expected) {
    CHECK(lines == expected);
  } };

  CHECK(run("set X=a\necho [%X%]\necho Hi! x!X!y\necho pad ") == 0);
  expect({ "[a]", "Hi! x!X!y", "pad " });
  CHECK(run("if 1==1 (\n  echo yes\n  echo more\n) else (\n  echo no\n)\necho end") == 0);
  expect({ "yes", "more", "end" });
  CHECK(run("for %%i in (\n  1\n  2\n) do (\n  echo %%i\n)\necho a ^\n  b\n") == 0);
  expect({ "1", "2", "a   b" });
  CHECK(run("for /f %%i in ('ver ^| find \"no such text\"') do (\n  echo %%i\n)\necho "
            "end") == 0);
  expect({ "end" });

  // An exit's own code, and never 0 for a failure: `goto` after an exit would make it so.
  CHECK(run("exit /b 3\necho never") == 3);
  CHECK(run("exit 4\necho never") == 4);
  CHECK(run("if 1==1 exit /b 5\necho never") == 5);
  CHECK(run("cmd /c exit 6 || (echo bad & exit /b 7)\necho never") == 7);
  expect({ "bad " });
  CHECK(run("if 1==1 (exit /b 8) else echo no\necho never") != 0);
  CHECK(run("cmd /c exit 6 || (exit /b 9) > nul\necho never") == 1);
  CHECK(run("cmd /c exit 6 || echo handled\ncmd /c exit 6 && exit /b 0\necho end") == 0);
  expect({ "handled", "end" });

  // The failing line's own errorlevel, wherever it is.
  CHECK(run("echo a\ncmd /c exit 7\necho never") == 7);
  expect({ "a" });
  CHECK(run("if 1==1 (\n  cmd /c exit 8\n  echo never\n)\necho never") == 8);
  expect({});
  CHECK(run("call :sub\necho never\nexit /b\n:sub\ncmd /c exit 9\necho never") == 9);
  expect({});
  CHECK(run("for %%i in (1 2) do (\n  echo %%i\n  cmd /c exit 10\n)\necho never") == 10);
  expect({ "1" });
  CHECK(run("call :sub\necho end\nexit /b\n:sub\necho sub") == 0);
  expect({ "sub", "end" });
}

// shell_run must return when the direct child exits, not when the pipes reach EOF: `start
// /b` hands our inherited stdout/stderr handles to a process that outlives the child, and
// waiting for EOF would pin us for that descendant's entire lifetime.
static constexpr char const *kLingeringDescendant{
  "start /b cmd /c \"ping -n 11 127.0.0.1 > nul\""  // ~10s, holds both inherited handles
};
static constexpr double kExitLatencyBudgetSec{ 5.0 };  // half the descendant's lifetime

static double run_with_lingering_descendant(std::string const &script,
                                            std::vector<std::string> &lines) {
  envy::shell_run_cfg inv{ .on_output_line =
                               [&](std::string_view line) { lines.emplace_back(line); },
                           .cwd = std::nullopt,
                           .env = envy::shell_getenv(),
                           .shell = envy::shell_choice::cmd };
  auto const start{ std::chrono::steady_clock::now() };
  auto const result{ envy::shell_run(script, inv) };
  std::chrono::duration<double> const elapsed{ std::chrono::steady_clock::now() - start };
  CHECK(result.exit_code == 0);
  return elapsed.count();
}

TEST_CASE("shell_run returns when child exits with descendant holding pipes") {
  std::vector<std::string> lines;
  double const elapsed{
    run_with_lingering_descendant(std::string{ "echo hi\n" } + kLingeringDescendant, lines)
  };
  CHECK(elapsed < kExitLatencyBudgetSec);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "hi");
}

TEST_CASE("shell_run returns when child exits with descendant still writing") {
  envy::shell_run_cfg const inv{
    .on_output_line = [](std::string_view) { ::Sleep(1); },  // slower than the writer
    .env = envy::shell_getenv(),
    .shell = envy::shell_choice::cmd,
  };
  auto const start{ std::chrono::steady_clock::now() };
  auto const result{ envy::shell_run(
      "start /b cmd /c \"for /L %%i in (1,1,200000) do @echo " + std::string(400, 'x') +
          "\"\necho hi",
      inv) };
  std::chrono::duration<double> const elapsed{ std::chrono::steady_clock::now() - start };
  CHECK(result.exit_code == 0);
  CHECK(elapsed.count() < kExitLatencyBudgetSec);
}

TEST_CASE("shell_run: a detached script that fails takes what it started with it") {
  std::string const marker{ "envy-test-" + std::to_string(::GetCurrentProcessId()) };
  auto const event{ ::CreateEventA(nullptr, TRUE, FALSE, marker.c_str()) };
  REQUIRE(event != nullptr);
  envy::shell_run_cfg const inv{ .env = envy::shell_getenv(),
                                 .shell = envy::shell_choice::powershell };
  auto const result{ envy::shell_run(
      "Start-Process powershell -NoNewWindow -ArgumentList '-NoProfile','-Command',"
      "'Start-Sleep 1; [Threading.EventWaitHandle]::OpenExisting(''" +
          marker + "'').Set()'\nexit 3",
      inv) };
  CHECK(result.exit_code == 3);
  CHECK(::WaitForSingleObject(event, 2500) == WAIT_TIMEOUT);  // set if it lived on
  ::CloseHandle(event);
}

TEST_CASE("shell_run delivers all pre-exit output despite lingering descendant") {
  std::vector<std::string> lines;
  double const elapsed{ run_with_lingering_descendant(
      std::string{ kLingeringDescendant } +
          "\nfor /L %%i in (1,1,200) do @echo 0123456789\necho tail",
      lines) };
  CHECK(elapsed < kExitLatencyBudgetSec);
  REQUIRE(lines.size() == 201);
  CHECK(lines[0] == "0123456789");
  CHECK(lines[200] == "tail");
}

#endif  // _WIN32
