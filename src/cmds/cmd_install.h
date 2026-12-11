#pragma once

#include "cmd.h"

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

// `envy install` past its prologue, `m` loaded into `c` as `cfg` anchors it: the command
// itself, and what `product --run` does first for a product INSTALL_ON_RUN lists.
// `quiet_idle` keeps cache hits at DEBUG, off a tool's stderr.
void install_project(cmd_install::cfg const &cfg,
                     manifest const &m,
                     cache &c,
                     bool quiet_idle);

}  // namespace envy
