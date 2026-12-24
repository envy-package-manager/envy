#pragma once

#include "manifest.h"
#include "util.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace envy {

class engine;
struct product_info;

// Bump when a product script's text changes: an install restamps older ones.
inline constexpr int kProductScriptVersion = 10;

// The shim's own: its stamp line pairs this with a digest of product_shim.c, so a POSIX
// script's bump leaves Windows bin dirs alone. Bump it to restamp shims of one source.
inline constexpr int kProductShimVersion = 8;

// The file install writes for `product_name`: a bash script on POSIX, the shim's bytes
// (the same for every product) on Windows.
std::string deploy_stamp_product_script(std::string_view product_name,
                                        platform_id platform);

// Refuse a bin dir whose own upward walk does not land on the manifest that owns it: the
// scripts written there resolve their project that way, so a layout that cannot
// round-trip deploys tools answering for a different project. Throws with the mismatch.
// Skipped for '@envy root "false"', which declares that the walk continues past this
// manifest -- and whose deployed files are byte-identical wherever the tree sits.
void deploy_verify_bin_dir(std::filesystem::path const &bin_dir,
                           std::filesystem::path const &manifest_path,
                           envy_meta const &meta);

// The OSs '@envy platforms' declares; throws if absent or invalid. No host default: a
// committed bin dir must not depend on the host that ran the command.
std::vector<platform_id> deploy_platforms(envy_meta const &meta);

// Creates the bin dir, then deploy_verify_bin_dir.
void deploy_prepare_bin_dir(std::filesystem::path const &bin_dir,
                            std::filesystem::path const &manifest_path,
                            envy_meta const &meta);

// The bin dir's files: `provided` and `m`'s COMMANDS, each name once. Throws for names one
// file would serve on a declared case-insensitive OS, and for one that is the manifest's.
std::vector<product_info> deploy_bin_entries(std::vector<product_info> provided,
                                             manifest const &m);

// install's bin-dir step: stamp declared launchers and product scripts; then delete
// envy's own for undeclared OSs and, with `prune`, scripts no product names.
void deploy_finalize(std::filesystem::path const &bin_dir,
                     std::vector<product_info> const &products,
                     std::vector<platform_id> const &platforms,
                     std::filesystem::path const &manifest_path,
                     envy_meta const &meta,
                     bool prune);

// Whether this envy keeps the bin dir's product scripts and phases may run them: readable
// '@envy platforms', and no '@envy version' or this envy's.
bool deploy_active(envy_meta const &meta);

// Whether `bin_dir`'s launcher walk, up to a '.git' dir or the root, meets an envy.lua;
// without one every script there fails. False for an empty path.
bool deploy_launcher_finds_manifest(std::filesystem::path const &bin_dir);

// Creates the launchers and product scripts missing from the bin dir for `eng`'s resolved
// graph, before its phases run; install reconciles the rest. A failure only warns.
void deploy_refresh(engine const &eng);

}  // namespace envy
