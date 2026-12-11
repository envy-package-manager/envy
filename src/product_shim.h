#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace envy {

// envy's half of the Windows product shim (src/resources/product_shim.c). The shim starts
// envy.bat with no arguments and these set, so envy.bat runs `envy --project <bin>`.
inline constexpr char kEnvShim[]{ "ENVY_SHIM" };                 // the product
inline constexpr char kEnvShimCmdline[]{ "ENVY_SHIM_CMDLINE" };  // the shim's command line

// `cmdline` split as the C runtime splits a Windows command line into argv. argv[0] ends
// at the first unquoted blank and escapes nothing. After it, 2N backslashes before '"' are
// N and the '"' toggles quoting; 2N+1 are N and a literal '"'; "" inside quotes is a
// literal '"'. UTF-8 in and out: no delimiter is a byte of a multibyte character.
std::vector<std::string> product_shim_split(std::string_view cmdline);

// What `argv` stands for when the shim started envy: [exe, --project, <bin>, product,
// --run, <product>, --, <args>...]. nullopt unless `argv` is exactly envy.bat's
// [exe, --project, <bin>]: its own `cache --self-deploy` pass inherits the variables too.
std::optional<std::vector<std::string>> product_shim_argv(
    std::vector<std::string> const &argv,
    std::string product,
    std::vector<std::string> args);

// main's first act: takes the variables out of the environment, so nothing envy starts
// sees them, and returns the argv main's stands for, if the shim started this envy.
std::optional<std::vector<std::string>> product_shim_take(int argc, char **argv);

}  // namespace envy
