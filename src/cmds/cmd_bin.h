#pragma once

#include "cmd.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace envy {

class cli_cmd;

// What a bin-dir entry runs: `bin/foo` is `envy bin foo`. Unqualified, the name's
// COMMANDS entry, else its product; --product and --command ask for one alone.
class cmd_bin : public cmd {
 public:
  struct cfg : cmd_cfg<cmd_bin>, cmd_project_anchor {
    std::string name;
    std::vector<std::string> args;  // the tool's, after '--'
    std::optional<std::filesystem::path> manifest_path;
    bool product{ false };
    bool command{ false };
  };

  static cli_cmd &register_cli(cli_cmd &app, cfg &c);

  cmd_bin(cfg cfg, std::optional<std::filesystem::path> const &cli_cache_root);

  void execute() override;

 private:
  cfg cfg_;
  std::optional<std::filesystem::path> cli_cache_root_;
};

}  // namespace envy
