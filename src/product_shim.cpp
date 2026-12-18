#include "product_shim.h"

#include "env_ops.h"
#include "platform.h"
#include "shell.h"
#include "util.h"

#include <cstddef>
#include <filesystem>
#include <iterator>
#include <stdexcept>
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
    std::string const *cmdline) {
  if (argv.size() != 3 || argv[1] != "--project" || product.empty()) {
    return std::nullopt;
  }
  if (!cmdline) {
    throw std::runtime_error{ std::string{ kEnvShimCmdline } + " is not set: '" + product +
                              "' would run without its arguments" };
  }
  auto args{ product_shim_split(*cmdline) };
  std::vector<std::string> out{ argv[0], argv[1], argv[2], "bin", {}, "--" };
  out[kNameAt] = std::move(product);
  out.insert(out.end(),  // past the shim's own name
             std::make_move_iterator(args.begin() + 1),
             std::make_move_iterator(args.end()));
  return out;
}

#ifdef _WIN32

namespace {

// The name the file at `path` is stored by. A path keeps its caller's spelling, which the
// file system matched case-blind (TOOL.EXE: tool.exe) or by 8.3 alias (LONGTO~1.EXE:
// longtoolname.exe). The path's own name if the lookup fails.
std::filesystem::path stored_name(std::filesystem::path const &path) {
  WIN32_FIND_DATAW found{};
  HANDLE const h{ ::FindFirstFileW(path.c_str(), &found) };
  if (h == INVALID_HANDLE_VALUE) { return path.filename(); }
  ::FindClose(h);
  return found.cFileName;
}

}  // namespace

std::optional<std::vector<std::string>> product_shim_take(int argc, char **argv) {
  shell_env_t const env{ shell_getenv() };  // UTF-8
  std::string const *const shim{ env_get(env, kEnvShim) };
  if (!shim) { return std::nullopt; }
  for (char const *name : { kEnvShim, kEnvShimCmdline, kEnvShimCwd }) {
    if (env_get(env, name)) { platform::env_var_unset(name); }
  }
  auto out{ product_shim_argv(
      std::vector<std::string>(argv, argv + argc),
      util_path_to_utf8(stored_name(util_path_from_utf8(*shim)).stem()),
      env_get(env, kEnvShimCmdline)) };
  if (!out) { return out; }

  // main's argv is the native encoding; plan_run converts it back.
  for (auto it{ out->begin() + kNameAt }; it != out->end(); ++it) {
    *it = util_path_from_utf8(*it).string();
  }
  if (std::string const *const cwd{ env_get(env, kEnvShimCwd) }) {
    std::error_code ec;  // gone since: the tool runs where cmd left it, as before the shim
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
