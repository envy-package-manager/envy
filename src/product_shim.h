#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace envy {

// envy's half of the Windows product shim (src/resources/product_shim.c). The shim starts
// envy.bat with no arguments and these set, so envy.bat runs `envy --project <bin>`.
inline constexpr char kEnvShim[]{ "ENVY_SHIM" };                 // the shim's path, as run
inline constexpr char kEnvShimCmdline[]{ "ENVY_SHIM_CMDLINE" };  // the shim's command line
inline constexpr char kEnvShimCwd[]{ "ENVY_SHIM_CWD" };          // the caller's directory

// `cmdline` split as the C runtime splits a Windows command line into argv. argv[0] ends
// at the first unquoted blank and escapes nothing. After it, 2N backslashes before '"' are
// N and the '"' toggles quoting; 2N+1 are N and a literal '"'; "" inside quotes is a
// literal '"'. UTF-8 in and out: no delimiter is a byte of a multibyte character.
std::vector<std::string> product_shim_split(std::string_view cmdline);

// What `argv` stands for when the shim started envy: [exe, --project, <bin>, bin,
// <product>, --, <args>...], the args `cmdline` split, less the shim's own argv[0].
// nullopt unless `argv` is exactly envy.bat's [exe, --project, <bin>]: its own `cache
// --self-deploy` pass inherits the variables too. Throws when it is but `cmdline` is
// null: a tool never runs without the arguments it was given.
std::optional<std::vector<std::string>> product_shim_argv(
    std::vector<std::string> const &argv,
    std::string product,
    std::string const *cmdline);

// main's first act: takes the variables out of the environment, so nothing envy starts
// sees them, and returns the argv main's stands for, if the shim started this envy. The
// product is the shim's file name as stored, less ".exe" (`TOOL` runs tool), and envy goes
// back to the caller's directory: cmd can't hold a UNC one. Windows only: POSIX has no
// shim, so there it returns nullopt and leaves the variables alone.
std::optional<std::vector<std::string>> product_shim_take(int argc, char **argv);

}  // namespace envy
