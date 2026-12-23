#include "bootstrap.h"

#include "embedded_init_resources.h"
#include "envy_release.h"
#include "platform.h"
#include "util.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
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

}  // namespace

fs::path bootstrap_script_path(fs::path const &bin_dir, platform_id platform) {
  return (platform == platform_id::WINDOWS) ? bin_dir / "envy.bat" : bin_dir / "envy";
}

bool bootstrap_is_envy_managed(fs::path const &path) {
  std::array<char, kBootstrapManagedHead> head{};  // the bin dir may hold large binaries
  std::ifstream in{ path, std::ios::binary };
  in.read(head.data(), head.size());
  return bootstrap_head_is_envy_managed({ head.data(), static_cast<size_t>(in.gcount()) });
}

bool bootstrap_head_is_envy_managed(std::string_view head) {
  std::string_view rest{ head.substr(0, kBootstrapManagedHead) };
  for (int i{ 0 }; i < 3 && !rest.empty(); ++i) {
    auto const nl{ rest.find('\n') };
    auto line{ rest.substr(0, nl) };
    rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
    auto const skip_blanks{ [&] {
      line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
    } };
    skip_blanks();
    for (std::string_view const token : { "#", "::", "rem ", "@rem " }) {
      if (!util_iequals_ascii(line.substr(0, token.size()), token)) { continue; }
      line.remove_prefix(token.size());
      skip_blanks();
      if (line.starts_with(kEnvyManagedMarker)) { return true; }
      break;
    }
  }
  return false;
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

}  // namespace envy
