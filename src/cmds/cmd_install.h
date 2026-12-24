#pragma once

#include "cmd.h"
#include "env_ops.h"
#include "platform.h"
#include "util.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace envy {

class cache;
class cli_cmd;
struct manifest;

class cmd_install : public cmd {
 public:
  struct cfg : cmd_cfg<cmd_install>, cmd_project_anchor {
    std::vector<std::string> queries;  // Optional: if empty, install all manifest packages
    std::optional<std::filesystem::path> manifest_path;
    bool subproject = false;  // If true, use nearest manifest instead of root
    bool sync_only = false;   // Stamp the bin dir; install nothing
    bool ignore_depot = false;
  };

  static cli_cmd &register_cli(cli_cmd &app, cfg &c);

  cmd_install(cfg cfg, std::optional<std::filesystem::path> const &cli_cache_root);

  void execute() override;

 private:
  cfg cfg_;
  std::optional<std::filesystem::path> cli_cache_root_;
};

// Holds `m`'s install lock, naming it to children (ENVY_INSTALLING). Empty, or throws if
// `required`, when a caller of this envy holds it, since that wait would never end. In a
// read-only cache there is no lock, and only the environment says who is above.
class install_lock_scope : unmovable {
 public:
  install_lock_scope(char const *cmd, cache &c, manifest const &m, bool required);
  explicit operator bool() const { return installing_.has_value(); }

 private:
  std::string key_, above_;  // this manifest; the installs above this call
  bool below_;               // one of those is this manifest's
  std::optional<platform::file_lock> lock_;
  std::optional<env_installing_scope> installing_;  // ends before the lock does
};

// `envy install` past its prologue, `m` loaded into `c` as `cfg` anchors it: the command
// itself, and what `envy bin` does first for a command whose `install` asks. One
// install of a manifest runs at a time. `for_run` is that pass: it waits like any install,
// except under one `ENVY_INSTALLING` names -- possibly this run's caller -- where it only
// tries the lock, returning false while that install holds it; a no-op stays off the
// tool's stderr and the project's shells.
bool install_project(cmd_install::cfg const &cfg,
                     manifest const &m,
                     cache &c,
                     bool for_run);

}  // namespace envy
