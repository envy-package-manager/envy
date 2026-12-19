#pragma once

#include "util.h"

#include <cstddef>
#include <filesystem>
#include <string_view>

namespace envy {

std::filesystem::path bootstrap_script_path(std::filesystem::path const &bin_dir,
                                            platform_id platform);  // envy or envy.bat

// Whether envy wrote `path`: a '#', 'rem' or '::' comment in its first three lines carries
// the envy-managed marker. A mention anywhere else, as in envy.lua, is no claim. The
// Windows product shim carries its line in the DOS header, after "MZ".
bool bootstrap_is_envy_managed(std::filesystem::path const &path);

// The same test on a file's first bytes; past kBootstrapManagedHead of them is never read.
inline constexpr std::size_t kBootstrapManagedHead{ 512 };
bool bootstrap_head_is_envy_managed(std::string_view head);

// Write bootstrap script to bin_dir for the given platform.
// - If file exists without marker: throws
// - If file exists with marker: updates if content differs
// - If file absent: creates
// Returns true if file was written, false if unchanged.
//
// Carries no project configuration: the mirror, the pinned version, and the sums pin are
// all read out of the manifest at run time by the script itself. Only envy's own upstream
// URLs are stamped, so a script is identical across every project on a given envy version.
bool bootstrap_write_script(std::filesystem::path const &bin_dir, platform_id platform);

}  // namespace envy
