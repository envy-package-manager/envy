#pragma once

#include "shell.h"
#include "util.h"

#include "sol/forward.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace envy {

// One variable's effect, as a spec's ENV declares it: `NAME = "v"` sets, `NAME = false`
// unsets, `NAME = { prepend =, append =, sep = }` wraps the current value.
struct env_set {
  std::string value;
};
struct env_unset {};
struct env_edit {
  std::vector<std::string> prepend;  // outermost first
  std::vector<std::string> append;   // innermost first
  std::string sep;
};
using env_op = std::variant<env_set, env_unset, env_edit>;

struct env_entry {
  std::string name;
  env_op op;
};
using env_ops = std::vector<env_entry>;  // one package's ENV, sorted by name

inline constexpr char kEnvStatePrefix[]{ "ENVY_ACTIVATE_" };
inline constexpr char kEnvStateRoot[]{ "ENVY_ACTIVATE_ROOT" };
inline constexpr char kEnvStateSchema[]{ "1" };
// The phase a bin-dir script runs under, for its `envy bin` (pkg_env_for_phase).
inline constexpr char kEnvPhase[]{ "ENVY_PHASE" };
// What enclosing COMMANDS runs installed first, per manifest, and from which inputs: a
// nested command skips what they covered while the manifest files and cache are the same.
inline constexpr char kEnvRunInstalled[]{ "ENVY_RUN_INSTALLED" };
// The COMMANDS names running above, per manifest: such a name runs its product.
inline constexpr char kEnvRunCommands[]{ "ENVY_RUN_COMMANDS" };
// The manifests whose installs hold their install lock above a process. An install names
// its own to the children it starts meanwhile, so a command they run skips its install
// pass rather than wait on that lock.
inline constexpr char kEnvInstalling[]{ "ENVY_INSTALLING" };
// DEFAULT_SHELL as the package work above found it, per manifest: what a script's ENV would
// make of it is another shell (engine::shell_for_children).
inline constexpr char kEnvRunShell[]{ "ENVY_RUN_SHELL" };
// What started a process and waits for it, per manifest (pkg_runs_above). Like the four
// before it, JSON (run_chain.h).
inline constexpr char kEnvRunsAbove[]{ "ENVY_RUNS_ABOVE" };

char env_path_sep();  // ':' on POSIX, ';' on Windows

// [A-Za-z_][A-Za-z0-9_]*: the names every shell can assign without quoting.
bool env_name_valid(std::string_view name);

// Windows names are case-insensitive; lookups and writes go through these so a map never
// holds both "Path" and "PATH". A write keeps an existing key's spelling.
std::string const *env_get(shell_env_t const &env, std::string_view name);
void env_put(shell_env_t &env, std::string_view name, std::string value);
void env_erase(shell_env_t &env, std::string_view name);

// Parse an ENV table. Throws naming `context` on a bad name, a reserved ENVY_ name, or a
// value that is not a string, false, or an edit table.
env_ops env_ops_parse(sol::object const &obj, std::string_view context);

// A set replaces, an unset removes, an edit wraps what is there. Layers applied later
// therefore win: their sets replace and their segments land outermost.
void env_ops_apply(shell_env_t &env, env_ops const &ops);

// What an activation recorded beyond the variables it touched.
struct env_state_fields {
  std::string root;     // canonical manifest dir
  std::string exe;      // binary that wrote the state; deactivation runs it
  std::string genfile;  // per-project counter file envy install bumps
  std::string gen;      // its contents at activation
  std::string pkgs;     // ':'-joined digests of the packages whose ENV it applied
};

// `live` with any activation undone: recorded names back to their backups, state removed.
// A schema this envy can't read throws -- or with `lenient`, only the state is dropped.
shell_env_t env_restore(shell_env_t const &live, bool lenient = false);

// Make this process's environment `to`, given it is `from` now: only differences written.
void env_write_process(shell_env_t const &from, shell_env_t const &to);

// The process's environment outside any project, captured once: activation undone, bin
// dirs off PATH, no ENVY_PROJECT_ROOT. What phases and Lua see.
shell_env_t const &env_pristine();

// env_pristine() as a child this process starts gets it: kEnvInstalling as the innermost
// live env_installing_scope sets it, if any.
shell_env_t env_for_children();

class env_installing_scope : unmovable {
 public:
  explicit env_installing_scope(std::string value);
  ~env_installing_scope();

 private:
  std::optional<std::string> prev_;
};

// `target` plus the state env_restore needs to get back to `base`: the touched names and
// a backup of each one `base` had.
shell_env_t env_with_state(shell_env_t const &base,
                           shell_env_t target,
                           env_state_fields const &fields);

// Names whose value differs between `a` and `b`, the ENVY_ACTIVATE_ state excluded.
std::vector<std::string> env_changed_names(shell_env_t const &a, shell_env_t const &b);

// `env` holds an activation of `root` (canonical manifest dir) this envy can read.
bool env_activation_of(shell_env_t const &env, std::string_view root);

// ...at generation `gen`: nothing to do or undo before running in it.
bool env_activation_current(shell_env_t const &env,
                            std::string_view root,
                            std::string_view gen);

// The package digests an activation in `env` recorded; nullopt when it recorded none.
std::optional<std::string> env_activation_pkgs(shell_env_t const &env);

enum class env_shell { BASH, ZSH, FISH, POWERSHELL, CMD };
std::optional<env_shell> env_shell_parse(std::string_view name);

// A script that, evaluated by `sh`, turns `from` into `to`. CMD: `set "NAME=value"` lines
// for envy.bat's `for /f`, then `exit /b 0`; a line break or 8191+ chars throws.
std::string env_script(env_shell sh, shell_env_t const &from, shell_env_t const &to);

}  // namespace envy
