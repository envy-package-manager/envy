#include "product_shim.h"

#include "env_ops.h"
#include "platform.h"
#include "shell.h"
#include "util.h"

#include <cstddef>
#include <filesystem>
#include <system_error>
#include <utility>

namespace envy {

std::vector<std::string> product_shim_split(std::string_view cmdline) {
  std::vector<std::string> argv;
  auto p{ cmdline.begin() };
  auto const end{ cmdline.end() };
  auto const blank{ [](char c) { return c == ' ' || c == '\t'; } };

  std::string arg0;  // quotes toggle and vanish; a backslash is a backslash
  for (bool quoted{ false }; p != end && (quoted || !blank(*p)); ++p) {
    if (*p == '"') {
      quoted = !quoted;
    } else {
      arg0.push_back(*p);
    }
  }
  argv.push_back(std::move(arg0));

  for (;;) {
    while (p != end && blank(*p)) { ++p; }
    if (p == end) { return argv; }
    std::string arg;
    bool quoted{ false };
    for (;;) {
      size_t slashes{ 0 };
      while (p != end && *p == '\\') {
        ++p;
        ++slashes;
      }
      bool literal{ true };
      if (p != end && *p == '"') {
        if (slashes % 2 == 0) {
          if (quoted && p + 1 != end && p[1] == '"') {
            ++p;  // "" in quotes: one literal '"', still quoted
          } else {
            literal = false;
            quoted = !quoted;
          }
        }
        slashes /= 2;
      }
      arg.append(slashes, '\\');
      if (p == end || (!quoted && blank(*p))) { break; }
      if (literal) { arg.push_back(*p); }
      ++p;
    }
    argv.push_back(std::move(arg));
  }
}

namespace {

// Where product_shim_argv puts the name: exe, --project, <bin>, bin, <name>.
constexpr std::size_t kNameAt{ 4 };

}  // namespace

std::optional<std::vector<std::string>> product_shim_argv(
    std::vector<std::string> const &argv,
    std::string product,
    std::vector<std::string> args) {
  if (argv.size() != 3 || argv[1] != "--project" || product.empty()) {
    return std::nullopt;
  }
  std::vector<std::string> out{ argv[0], argv[1], argv[2], "bin", {}, "--" };
  out[kNameAt] = std::move(product);
  for (auto &a : args) { out.push_back(std::move(a)); }
  return out;
}

#ifdef _WIN32

std::optional<std::vector<std::string>> product_shim_take(int argc, char **argv) {
  shell_env_t const env{ shell_getenv() };  // UTF-8
  std::string const *const shim{ env_get(env, kEnvShim) };
  if (!shim) { return std::nullopt; }
  std::string const *const cmdline{ env_get(env, kEnvShimCmdline) };
  auto args{ cmdline ? product_shim_split(*cmdline) : std::vector<std::string>{} };
  for (char const *name : { kEnvShim, kEnvShimCmdline, kEnvShimCwd }) {
    if (env_get(env, name)) { platform::env_var_unset(name); }
  }
  if (!args.empty()) { args.erase(args.begin()); }  // the shim's own name

  // main's argv is the native encoding; plan_run converts it back.
  auto const native{ [](std::string const &utf8) {
    return util_path_from_utf8(utf8).string();
  } };
  for (auto &a : args) { a = native(a); }
  auto out{ product_shim_argv(std::vector<std::string>(argv, argv + argc),
                              util_path_from_utf8(*shim).stem().string(),
                              std::move(args)) };
  if (!out) { return out; }

  // The spelling the file has, not the caller's: NTFS matched `TOOL` to tool.exe.
  std::string &name{ (*out)[kNameAt] };
  std::string const file{ name + ".exe" };
  std::error_code ec;
  for (std::filesystem::directory_iterator it{ (*out)[2], ec }, end; !ec && it != end;
       it.increment(ec)) {
    std::string const stored{ it->path().filename().string() };
    if (util_iequals_ascii(stored, file)) {
      name = stored.substr(0, stored.size() - 4);
      break;
    }
  }
  if (std::string const *const cwd{ env_get(env, kEnvShimCwd) }) {
    // Gone since: the tool runs where cmd left it, as before the shim.
    std::filesystem::current_path(util_path_from_utf8(*cwd), ec);
  }
  return out;
}

#else

std::optional<std::vector<std::string>> product_shim_take(int, char **) {
  return std::nullopt;  // no shim: an ENVY_SHIM here is anyone's
}

#endif

}  // namespace envy
