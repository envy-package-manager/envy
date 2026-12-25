#pragma once

#include "util.h"

#include "sol/forward.hpp"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace envy {

using shell_env_t = std::unordered_map<std::string, std::string>;

struct shell_result {
  int exit_code;
  std::optional<int> signal;
};

enum class shell_stream { std_out, std_err };
enum class shell_choice { bash, sh, cmd, powershell };

// Custom shell configuration for file mode (script written to temp file)
struct custom_shell_file {
  std::vector<std::string> argv;  // first element is shell executable path
  std::string ext;                // Required, e.g. ".tcl", ".sh"
};

// Custom shell configuration for inline mode (script passed as command-line argument)
struct custom_shell_inline {
  std::vector<std::string> argv;  // first element is shell executable path
};

using custom_shell = std::variant<custom_shell_file, custom_shell_inline>;
using resolved_shell = std::variant<shell_choice, custom_shell_file, custom_shell_inline>;

// Manifest DEFAULT_SHELL value (resolved to constant or custom shell)
using default_shell_value =
    std::variant<shell_choice,  // Built-in: ENVY_SHELL.BASH, etc.
                 custom_shell   // Custom: {file = ..., ext = ...} or {inline = ...}
                 >;

// Manifest DEFAULT_SHELL configuration (optional, nullopt if not specified)
using default_shell_cfg_t = std::optional<default_shell_value>;

// DEFAULT_SHELL as declared, parsed but not necessarily evaluated. A value form
// resolves at manifest load; a function form cannot, because naming an envy-managed
// interpreter needs `depends` installed first — so it is evaluated on first use, to
// another of these: a value form, keyed as one.
struct default_shell_decl {
  std::vector<std::string> depends;  // package identities, resolved against PACKAGES
  bool is_function{ false };
  default_shell_cfg_t value;  // set only when !is_function
  std::string key;            // for hashes, less `depends`; empty: the platform built-in
  std::vector<std::filesystem::path> keyed_files;  // those whose content `key` counts
  std::set<std::string> read_env;                  // what the function that gave this
  std::set<std::filesystem::path> read_files;      // read as it ran
};

// The platform's built-in shell: envy.run's absent DEFAULT_SHELL.
#if defined(_WIN32)
inline constexpr shell_choice kShellPlatformDefault{ shell_choice::powershell };
#else
inline constexpr shell_choice kShellPlatformDefault{ shell_choice::bash };
#endif

// Resolve manifest default shell (or platform default if unset)
resolved_shell shell_resolve_default(default_shell_cfg_t const *cfg);

// How a script relates to the terminal envy runs on.
enum class shell_terminal {
  DETACHED,     // has none, in a session of its own: a prompt fails instead of waiting
  SHARED,       // envy's foreground group, so `sudo` can prompt on /dev/tty; stdin closed
  INTERACTIVE,  // SHARED with envy's stdin; without line callbacks, its output is stderr
};

struct shell_run_cfg {
  std::function<void(std::string_view)> on_output_line;
  std::function<void(std::string_view)> on_stdout_line;
  std::function<void(std::string_view)> on_stderr_line;
  std::optional<std::filesystem::path> cwd;
  shell_env_t env;
  resolved_shell shell{ shell_resolve_default(nullptr) };
  bool check{ true };
  shell_terminal terminal{ shell_terminal::DETACHED };
};

shell_choice shell_parse_choice(std::optional<std::string_view> value);

// `v` as one single-quoted word: POSIX sh escapes `'` as `'\''`; PowerShell doubles `'`
// and U+2018..U+201B, which it also reads as single quotes.
void shell_append_quoted_posix(std::string &out, std::string_view v);
void shell_append_quoted_pwsh(std::string &out, std::string_view v);

// argv as one line of an envy.run script for `shell`, quoting only what needs it -- and
// a program named without a directory, which could otherwise read as a keyword or
// builtin. POSIX: single quotes. PowerShell: single quotes behind `&`; refuses what
// powershell.exe 5.1 cannot hand a native program intact (empty, `"`, a spaced argument
// ending in `\`), and cmd's metacharacters for a .bat/.cmd, which it hands them unquoted
// through cmd. cmd: double quotes, `%` doubled for the batch file, backslashes doubled
// before a closing quote, `call` before a .bat/.cmd so the script resumes; refuses `"`,
// and
// `%`/`^` behind `call`. Line breaks are refused outside POSIX.
std::string shell_quote_argv(std::vector<std::string> const &argv, shell_choice shell);

// A batch file that runs `script` as if it were one; with `check`, the first line to fail
// ends it with that errorlevel. A line that is only part of a statement goes unchecked:
// one opening or closing a block, ending in `^` or an open quote, or within a `for` list.
std::string shell_cmd_script(std::string_view script, bool check);

// How a COMMANDS string runs: `script` in `shell` as a program named `name`, `args` the
// shell's own ("$@", $args, a custom shell's trailing argv). PowerShell runs a script
// file and reads its args from `env`, so no command line re-parses them; cmd is refused,
// since it would. A script file lands once under `script_dir`, named by its content.
// `run_env` is the environment it runs in: PowerShell throws if it already sets any
// ENVY_COMMAND_ARGS<n>, the names only envy may set.
struct shell_command {
  std::vector<std::string> argv;  // UTF-8, as shell_exec reads it
  shell_env_t env;                // set in the command's env
};
shell_command shell_command_for(resolved_shell const &shell,
                                std::string_view script,
                                std::string_view name,
                                std::vector<std::string> const &args,
                                std::filesystem::path const &script_dir,
                                shell_env_t const &run_env);

// Throws unless `shell` runs a COMMANDS string on this host: never cmd, built in or a
// custom shell's program, which re-parses the args as code.
void shell_check_command_shell(resolved_shell const &shell);

// shell_command_for's built-in shells, per platform, once shell_check_command_shell
// passes.
shell_command shell_builtin_command(shell_choice shell,
                                    std::string_view script,
                                    std::string_view name,
                                    std::vector<std::string> const &args,
                                    std::filesystem::path const &script_dir,
                                    shell_env_t const &run_env);

// `content` as `<dir>/<hash16><ext>`, named by content and `ext`: an exec leaves no one
// to delete it, and the next run of the same script finds it in place.
std::filesystem::path shell_script_file(std::string_view content,
                                        std::string_view ext,
                                        std::filesystem::path const &dir);

// Validate custom shell configuration (checks executable exists and is accessible)
void shell_validate_custom(custom_shell const &cfg);

// Parse custom shell from sol2 table
custom_shell shell_parse_custom_from_lua(sol::table const &tbl);

// Initialize shell subsystem (must be called early in main before any shell_run calls)
void shell_init();

shell_env_t shell_getenv();

// Returns when the shell exits. On POSIX a DETACHED script that fails, or any whose line
// callback throws, takes all it started with it; one that succeeds may leave processes.
shell_result shell_run(std::string_view script, shell_run_cfg const &cfg);

// `name` searched along `path_list` (PATHEXT applied on Windows), relative entries under
// `base`, skipping empty entries -- the cwd -- and files `skip` turns down.
std::optional<std::filesystem::path> shell_find_executable(
    std::string_view name,
    std::string_view path_list,
    std::filesystem::path const &base = {},
    function_ref<bool(std::filesystem::path const &)> skip = {});

// Become argv[0] (PATH-searched unless a path) with this env and stdio: POSIX execs;
// Windows runs it (.bat/.cmd via cmd.exe), leaves Ctrl-C to it, returns its exit code.
// argv is UTF-8, which Windows decodes; POSIX passes the bytes through.
int shell_exec(std::vector<std::string> const &argv);

// A program envy talks to over its stdin and stdout, as `ssh` to a git server. In a
// session of its own with no terminal, so it can't prompt; it and all it started end with
// this.
class shell_pipe : unmovable {
 public:
  // argv[0] is a path, not searched for. `env` is its whole environment.
  shell_pipe(std::vector<std::string> const &argv, shell_env_t const &env);
  ~shell_pipe();

  // Waits for bytes and returns how many it put at `to`: 0 once there will be no more.
  // Either throws std::errc::timed_out when nothing moves for `patience`.
  size_t read(char *to, size_t size, std::chrono::milliseconds patience);
  void write(std::string_view bytes, std::chrono::milliseconds patience);

  // Hangs up, and returns its exit code; nullopt if it still runs after `grace`.
  std::optional<int> finish(std::chrono::milliseconds grace);

  std::string errors() const;  // the end of what it wrote to stderr, once finished

 private:
  struct impl;
  file_ptr_t stderr_;  // a file, so that nobody has to drain it
  std::unique_ptr<impl> m;
};

}  // namespace envy
