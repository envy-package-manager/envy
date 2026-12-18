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

// 9 is `envy bin <name>`, a command or product; 8 is a native shim on Windows
// (src/resources/product_shim.c); 7 sources the launcher; 6 finds it without a subshell;
// 5 is one `envy product --run` line owning PATH, ENVY_PROJECT_ROOT and activation; 4
// strict bash; 3 prefixed ENVY_.
inline constexpr int kProductScriptVersion = 9;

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

// Whether `on_disk`, a bin dir's Windows product file, is `shim` already: the same "MZ"
// and stamp line (schema, digest of product_shim.c) in the DOS header's first 0x3C
// bytes. Another MSVC's build of that source differs past them; rewriting it would only
// trade bytes between hosts that embed different builds.
bool deploy_shim_current(std::string_view on_disk, std::string_view shim);

// What the bin dir holds a file for: `products`, plus each of `m`'s COMMANDS on every
// platform -- the product's file where one shares its name. Throws for two whose names
// differ by case alone on an OS '@envy platforms' declares: NTFS and APFS hold one file.
// Throws for one whose file would be the manifest itself ('@envy bin "."').
std::vector<product_info> deploy_bin_entries(std::vector<product_info> products,
                                             manifest const &m);

// install's bin-dir step: stamp declared launchers, product scripts per '@envy deploy';
// then delete envy's own for undeclared OSs and, with `prune`, scripts no product names.
void deploy_finalize(std::filesystem::path const &bin_dir,
                     std::vector<product_info> const &products,
                     std::vector<platform_id> const &platforms,
                     std::filesystem::path const &manifest_path,
                     envy_meta const &meta,
                     bool prune);

// Whether this envy keeps the bin dir's product scripts and phases may run them: '@envy
// deploy', readable platforms, and no '@envy version' or this envy's.
bool deploy_active(envy_meta const &meta);

// Creates the launchers and product scripts missing from the bin dir for `eng`'s resolved
// graph, before its phases run; install reconciles the rest. A failure only warns.
void deploy_refresh(engine const &eng);

}  // namespace envy
