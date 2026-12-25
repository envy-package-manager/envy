#pragma once

#include "env_ops.h"
#include "pkg_phase.h"
#include "platform.h"
#include "tui.h"

#include "sol/forward.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace envy {

class engine;
struct default_shell_decl;
struct manifest;
struct pkg;
struct phase_context;

// Where a cache-managed package's payload lands, without touching the cache: the hash and
// label check will use, as product prediction does.
std::filesystem::path pkg_predicted_path(pkg *p);

// The root a phase's dependency ENV and pkg_state_dir hang from: its env_root, else its
// lock's tmp dir; nullopt when it has neither, or names no package.
std::optional<std::filesystem::path> pkg_env_root(phase_context const *ctx);

// Calls `fn`, ENV's or a command function, as both are called: (pkg_dir -- nil when
// user-managed --, pkg_state_dir under `root`, a fresh copy of the options). Lua locked.
sol::object pkg_env_call(pkg *p,
                         sol::state_view lua,
                         sol::object const &fn,
                         std::string_view what,
                         std::optional<std::filesystem::path> const &pkg_path,
                         std::filesystem::path const &root);

// p's ENV for one consumer (nullopt: none declared), its pkg_state_dir under `root`.
std::optional<env_ops> pkg_env_eval(pkg *p,
                                    std::optional<std::filesystem::path> const &pkg_path,
                                    std::filesystem::path const &root);

// The pre-activation env plus the ENV of p's `phase` closure, deepest first (ties by key);
// payload phases under deploy_active also get the bin dir behind it, and kEnvPhase, when
// its launcher finds a manifest (deploy_launcher_finds_manifest).
// Children learn who runs them; `work` says which SETUP verb: kWorkCheck or pkg_work_pair.
shell_env_t pkg_env_for_phase(pkg *p,
                              pkg_phase phase,
                              std::filesystem::path const &root,
                              std::string_view work = {});

// What of a package runs above a call, beside its build or spec fetch ("").
inline constexpr char kWorkCheck[]{ " CHECK" };             // any pair's
inline constexpr char kWorkCheckAgain[]{ " CHECK again" };  // one below a CHECK
std::string pkg_work_pair(std::string_view pair);           // a pair, holding its lock

// Whether `p`'s `work` started this process, which it may be waiting for, or not.
bool pkg_runs_above(pkg const *p, std::string_view work);

// engine::shell_for_children of the envy whose script started this one, for its manifest.
std::optional<default_shell_decl> pkg_shell_from_above(manifest const &m);

// Whether what supplies DEFAULT_SHELL did.
bool pkg_shell_above(engine const &eng);

// For cache::ensure_*, a lock_wait_spinner that says when `p`'s `work` started this call,
// and gives up in a few seconds unless that left it in the background: each awaits the
// other.
platform::file_lock::contended_cb_t pkg_lock_wait(pkg const *p,
                                                  std::string_view work,
                                                  tui::section_handle section,
                                                  std::string what);

// envy.run's base env: pkg_env_for_phase at the context's phase and root (builtin_shell
// or not), or the pre-activation env when the context names no package or no root.
shell_env_t pkg_env_for_context(phase_context const *ctx);

}  // namespace envy
