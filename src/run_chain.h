#pragma once

#include "shell.h"

#include "picojson.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace envy {

// What runs above this call, as the environment carries it down a call chain, each a JSON
// value keyed by run_chain_key (the last also by cache); a malformed or too deeply nested
// value counts as absent:
// - kEnvRunInstalled: { key: { "digest": hex, "installed": true | [query...] } }, the
//   COMMANDS install passes that covered a manifest, valid while its inputs still digest
//   the same;
// - kEnvRunCommands: { key: [name...] }, the COMMANDS running;
// - kEnvRunShell: { key: { "digest": hex, "key": hex, "builtin" | "file" | "inline": ... }
// },
//   the shell its packages get, valid as the first is;
// - kEnvInstalling: [key...], the installs holding a manifest's install lock;
// - kEnvRunsAbove: { key: [mark...] }, the package work that started this process.

// JSON from the environment, or nullopt: empty (absent), unreadable, or nested past a few
// levels -- picojson recurses per level, so a hostile value would overflow the stack.
std::optional<picojson::value> run_chain_parse(std::string_view raw);

// What an install pass covered: all of `envy install`, or these queries.
struct run_marker {
  bool all{ false };
  std::vector<std::string> queries;
};

// A manifest's key: its canonical path.
std::string run_chain_key(std::filesystem::path const &manifest);

// The pass recorded for `key`, if made from inputs that still digest to `digest`.
std::optional<run_marker> run_chain_installed(std::string_view raw,
                                              std::string const &key,
                                              std::string const &digest);
// `raw` recording `r` for `key`; other manifests' entries stay.
std::string run_chain_with_installed(std::string_view raw,
                                     std::string const &key,
                                     std::string const &digest,
                                     run_marker const &r);

// Whether `have` installed everything `want` asks for.
bool run_marker_covers(std::optional<run_marker> const &have, run_marker const &want);
run_marker run_marker_merged(std::optional<run_marker> have, run_marker const &want);

// A shell's `value` and `key` recorded for a manifest.
std::optional<default_shell_decl> run_chain_shell(std::string_view raw,
                                                  std::string const &key,
                                                  std::string const &digest);
std::string run_chain_with_shell(std::string_view raw,
                                 std::string const &key,
                                 std::string const &digest,
                                 default_shell_decl const &shell);

bool run_chain_running(std::string_view raw,
                       std::string const &key,
                       std::string const &name);
std::string run_chain_with_running(std::string_view raw,
                                   std::string const &key,
                                   std::string const &name);

// `raw` once a call below all it names was left in the background: they may end first.
std::string run_chain_with_left(std::string_view raw);
bool run_chain_left(std::string_view raw, std::string const &key, std::string const &name);

bool run_chain_installing(std::string_view raw, std::string const &key);
std::string run_chain_with_installing(std::string_view raw, std::string const &key);

}  // namespace envy
