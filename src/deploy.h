#pragma once

#include "manifest.h"
#include "util.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace envy {

struct product_info;

// 7 sources the launcher; 6 finds it without a subshell; 5 is one `envy product --run`
// line owning PATH, ENVY_PROJECT_ROOT and activation; 4 strict bash; 3 prefixed ENVY_.
inline constexpr int kProductScriptVersion = 7;

std::string deploy_stamp_product_script(std::string_view product_name,
                                        platform_id platform);

// Writes each product's script for each declared platform; deletes envy's own scripts for
// any other. `prune` also deletes those no product names: right only for the whole graph.
void deploy_product_scripts(std::filesystem::path const &bin_dir,
                            std::vector<product_info> const &products,
                            bool strict,
                            std::vector<platform_id> const &platforms,
                            bool prune);

// Refuse a bin dir whose own upward walk does not land on the manifest that owns it: the
// scripts written there resolve their project that way, so a layout that cannot
// round-trip deploys tools answering for a different project. Throws with the mismatch.
// Skipped for '@envy root "false"', which declares that the walk continues past this
// manifest -- and whose deployed files are byte-identical wherever the tree sits.
void deploy_verify_bin_dir(std::filesystem::path const &bin_dir,
                           std::filesystem::path const &manifest_path,
                           envy_meta const &meta);

// The OSs '@envy platforms' declares. Throws, naming cmd, when the manifest leaves it out:
// a bin dir is committed, so what lands in it can't depend on which host ran the command.
std::vector<platform_id> deploy_platforms(envy_meta const &meta, std::string_view cmd);

// `install`'s bin-dir step: refresh the bootstrap script for each declared platform and
// delete envy's own for any other, then either deploy product scripts ('@envy deploy') or
// explain how to turn deployment on. manifest_path names the file in the disabled hint;
// meta supplies the '@envy version' the stamp is checked against.
void deploy_finalize(std::filesystem::path const &bin_dir,
                     std::vector<product_info> const &products,
                     std::vector<platform_id> const &platforms,
                     bool strict,
                     std::filesystem::path const &manifest_path,
                     envy_meta const &meta,
                     bool prune);

}  // namespace envy
