#include "bootstrap.h"

#include "embedded_init_resources.h"
#include "envy_release.h"
#include "platform.h"
#include "util.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

#ifndef ENVY_VERSION_STR
#error "ENVY_VERSION_STR must be defined by the build system"
#endif

namespace envy {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kEnvyManagedMarker{ "envy-managed" };

std::string get_bootstrap_template(platform_id platform) {
  switch (platform) {
    case platform_id::POSIX: return util_unpack_resource(embedded::kBootstrapPosix);
    case platform_id::WINDOWS: return util_unpack_resource(embedded::kBootstrapWindows);
    default: throw std::logic_error("unhandled platform_id in get_bootstrap_template");
  }
}

void replace_all(std::string &s, std::string_view from, std::string_view to) {
  size_t pos{ 0 };
  while ((pos = s.find(from, pos)) != std::string::npos) {
    s.replace(pos, from.length(), to);
    pos += to.length();
  }
}

std::string stamp_bootstrap(platform_id platform) {
  std::string result{ get_bootstrap_template(platform) };
  replace_all(result, "@@ENVY_VERSION@@", ENVY_VERSION_STR);
  // Both URLs are envy's own upstream, never a project's mirror: the script resolves
  // `@envy mirror` out of the manifest at run time and only falls back to these. Stamped
  // rather than hardcoded in the scripts so relocating the project stays a one-line edit
  // in envy_release.h.
  replace_all(result, "@@DOWNLOAD_URL@@", kEnvyReleaseDownloadUrl);
  replace_all(result, "@@LATEST_URL@@", kEnvyReleaseLatestUrl);
  replace_all(result, "@@MIN_DIRECTIVE_VERSION@@", kEnvyMinDirectiveVersion);
  return result;  // LF as embedded; util_write_script owns the newline policy
}

std::string read_file_content(fs::path const &path) {
  if (!fs::exists(path)) { return {}; }
  std::ifstream in{ path, std::ios::binary };
  if (!in) { return {}; }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

fs::path bootstrap_script_path(fs::path const &bin_dir, platform_id platform) {
  return (platform == platform_id::WINDOWS) ? bin_dir / "envy.bat" : bin_dir / "envy";
}

}  // namespace

bool bootstrap_is_envy_managed(fs::path const &path) {
  std::string const content{ read_file_content(path) };
  return content.find(kEnvyManagedMarker) != std::string::npos;
}

bool bootstrap_write_script(fs::path const &bin_dir, platform_id platform) {
  fs::path const script_path{ bootstrap_script_path(bin_dir, platform) };

  // Check if existing file is envy-managed
  if (fs::exists(script_path) && !bootstrap_is_envy_managed(script_path)) {
    throw_runtime_error({ "bootstrap: file '",
                          script_path,
                          "' exists but is not envy-managed. Remove manually to allow "
                          "envy to manage it." });
  }

  return util_write_script(script_path, stamp_bootstrap(platform), platform) !=
         script_write::UNCHANGED;
}

bool bootstrap_remove_script(fs::path const &bin_dir, platform_id platform) {
  fs::path const script_path{ bootstrap_script_path(bin_dir, platform) };
  if (!bootstrap_is_envy_managed(script_path)) { return false; }  // absent reads as ""

  std::error_code ec;
  fs::remove(script_path, ec);
  if (ec) {
    throw_system_error(ec.value(),
                       ec.category(),
                       { "bootstrap: failed to remove ", script_path });
  }
  return true;
}

}  // namespace envy
