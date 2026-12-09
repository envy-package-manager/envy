#include "cmd_shell.h"

#include "manifest.h"
#include "util.h"

#include "cache.h"
#include "cmd_init.h"
#include "platform.h"
#include "self_deploy.h"
#include "tui.h"

#include "cli_parse.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace envy {

namespace fs = std::filesystem;

namespace {

struct shell_info {
  char const *name;
  char const *ext;
  char const *profile_hint;
  char const *source_cmd;  // e.g. "source" or "."
};

// clang-format off
constexpr shell_info kShells[] = {
  {"bash",       "bash", "~/.bashrc",                  "source"},
  {"zsh",        "zsh",  "~/.zshrc",                   "source"},
  {"fish",       "fish", "~/.config/fish/config.fish", "source"},
  {"powershell", "ps1",  "$PROFILE",                   "."},
};
// clang-format on

shell_info const *find_shell(std::string const &name) {
  for (auto const &s : kShells) {
    if (s.name == name) { return &s; }
  }
  return nullptr;
}

// The project's cache, else the user-wide one. nullopt on a throw, which must neither fail
// `envy shell` (nothing moves the hook path) nor pick a tree to deploy into.
std::optional<cache_root_resolution> project_cache_best_effort(
    std::optional<fs::path> const &cli_cache_root,
    std::optional<fs::path> const &project_dir) {
  try {
    auto const start{ manifest::discovery_start_dir(project_dir) };
    auto const found{ manifest::discover(false, start) };
    return resolve_cache_root(
        found ? found->meta.cache_request(cli_cache_root, found->path.parent_path())
              : envy_meta{}.cache_request(cli_cache_root, {}));
  } catch (std::exception const &) { return std::nullopt; }
}

}  // namespace

cli_cmd &cmd_shell::register_cli(cli_cmd &app, cfg &c) {
  auto &sub{ app.sub("shell", "Print shell hook source line for your profile") };
  sub.pos("shell", c.shell, "Shell name (bash, zsh, fish, powershell)")
      .required()
      .one_of("bash,zsh,fish,powershell");
  return sub;
}

cmd_shell::cmd_shell(cmd_shell::cfg cfg, std::optional<fs::path> const &cli_cache_root)
    : cfg_{ std::move(cfg) }, cli_cache_root_{ cli_cache_root } {}

void cmd_shell::execute() {
  auto const *si{ find_shell(cfg_.shell) };
  if (!si) {
    throw_runtime_error({ "shell: unsupported shell '",
                          cfg_.shell,
                          "'. Use: bash, zsh, fish, powershell" });
  }

  // A profile sources one path for every directory the shell visits, so no project tier
  // moves the hook root -- and a local-cache project never populates it at all.
  auto const hook_root{ resolve_user_wide_cache_root(cli_cache_root_) };
  if (!hook_root) {
    throw_runtime_error({ "shell: cannot determine a user-wide cache root (",
                          platform::get_default_cache_root_env_vars(),
                          " unset or relative), so shell hooks have nowhere to live. Set "
                          "ENVY_CACHE_ROOT." });
  }

  auto const project{ project_cache_best_effort(cli_cache_root_, cfg_.project_dir) };
  bool const project_is_local{ project && project->mode == cache_mode::LOCAL };
  if (project) { self_deploy::ensure(project->root, project->mode); }  // writes the hooks

  // Named rather than deleted: it may be the file the user's profile sources today, and
  // nothing refreshes it any more, so its version stamp is frozen wherever it stopped.
  if (project && project_is_local && fs::exists(project->root / "shell")) {
    tui::warn("Ignoring stale shell hooks under %s",
              (project->root / "shell").string().c_str());
    tui::warn(
        "An older envy wrote them there. Source the path below instead, then "
        "delete that directory.");
  }

  fs::path const hook_path{ *hook_root / "shell" / ("hook." + std::string{ si->ext }) };
  if (!fs::exists(hook_path)) {
    // "Run any envy command" is advice a local-cache-only user cannot act on.
    throw_runtime_error(
        { "shell: hook file not found at ",
          hook_path,
          ". ",
          (project_is_local
               ? "This project uses its own cache tree, which never populates shell "
                 "hooks. "
                 "Run an envy command in a project on the user-wide cache, or set "
                 "ENVY_CACHE_ROOT."
               : "Self-deploy did not write it; see any warning above.") });
  }

  std::string const portable{ make_portable_path(hook_path) };

  // Convert VS Code-style env placeholders to shell-native syntax for display
  std::string display_path{ portable };
  if (cfg_.shell != "powershell") {
    // bash/zsh/fish use $HOME; make_portable_path() returns ${env:HOME} on
    // Unix and ${env:USERPROFILE} on Windows — map both to $HOME.
    constexpr std::string_view kEnvHome{ "${env:HOME}" };
    constexpr std::string_view kEnvUserProfile{ "${env:USERPROFILE}" };

    auto pos{ display_path.find(kEnvHome) };
    if (pos != std::string::npos) { display_path.replace(pos, kEnvHome.size(), "$HOME"); }
    pos = display_path.find(kEnvUserProfile);
    if (pos != std::string::npos) {
      display_path.replace(pos, kEnvUserProfile.size(), "$HOME");
    }
  }

  std::string const source_line{ [&] {
    std::ostringstream oss;
    oss << si->source_cmd << " \"" << display_path << '"';
    return oss.str();
  }() };

  tui::info("Add this line to %s:", si->profile_hint);
  tui::info("");
  tui::info("  %s", source_line.c_str());
  tui::info("");

  // Only an override earns it now: hooks never live in a project tree, and the platform
  // default is not "easily lost" in any sense worth a line of output.
  if (cli_cache_root_) {
    tui::warn("Hook files are stored in cache at %s", hook_root->string().c_str());
    tui::warn("Moving or deleting this cache will break shell integration.");
  }

  tui::info("Then restart your shell or run the command directly.");
}

}  // namespace envy
