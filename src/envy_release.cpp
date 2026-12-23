#include "envy_release.h"

#include "fetch.h"
#include "platform.h"
#include "semver.h"
#include "sha256.h"
#include "tui_actions.h"
#include "util.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <variant>
#include <vector>

namespace envy {

namespace {

// Both sides are meant to be 64-digit hex, so comparing digit values is an exact match
// that is also case-insensitive: `sha256sum` emits lowercase while `certutil` and
// `Get-FileHash` emit uppercase, and a hand-pasted pin can be either. A non-hex digit on
// either side compares unequal, so a garbage pin surfaces as a mismatch, not a false pass.
bool hex_equal(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) { return false; }
  for (size_t i{ 0 }; i < a.size(); ++i) {
    int const x{ util_hex_char_to_int(a[i]) };
    if (x < 0 || x != util_hex_char_to_int(b[i])) { return false; }
  }
  return true;
}

}  // namespace

bool envy_release_version_is_valid(std::string_view version) {
  int fields{ 1 };
  bool digit{ false };  // in the current field
  for (char const c : version) {
    if (c >= '0' && c <= '9') {
      digit = true;
    } else if (c != '.' || !digit || ++fields > 3) {
      return false;
    } else {
      digit = false;
    }
  }
  return fields == 3 && digit;
}

std::string_view envy_release_strip_trailing_slashes(std::string_view s) {
  while (s.ends_with('/')) { s.remove_suffix(1); }
  return s;
}

std::string envy_release_mirror(char const *env_mirror,
                                std::optional<std::string> const &manifest_mirror) {
  std::string_view const m{ env_mirror && *env_mirror ? env_mirror
                            : manifest_mirror         ? *manifest_mirror
                                                      : kEnvyReleaseDownloadUrl };
  return std::string{ envy_release_strip_trailing_slashes(m) };
}

bool envy_release_version_less(std::string_view a, std::string_view b) {
  nsv_semver_t va{}, vb{};
  return semver_parse(va, a) == NSV_RET_OK && semver_parse(vb, b) == NSV_RET_OK &&
         nsv_cmp(&va, &vb) == NSV_CMP_LT;
}

std::string_view envy_release_archive_ext(std::string_view os) {
  return os == "windows" ? ".zip" : ".tar.gz";
}

std::string envy_release_archive_name(std::string_view os, std::string_view arch) {
  std::ostringstream ss;
  ss << "envy-" << os << '-' << arch << envy_release_archive_ext(os);
  return ss.str();
}

std::string envy_release_url(std::string_view mirror_base,
                             std::string_view version,
                             std::string_view os,
                             std::string_view arch) {
  std::ostringstream ss;
  ss << mirror_base << "/v" << version << '/' << envy_release_archive_name(os, arch);
  return ss.str();
}

std::string envy_release_sums_url(std::string_view mirror_base, std::string_view version) {
  std::ostringstream ss;
  ss << mirror_base << "/v" << version << '/' << kEnvyReleaseSumsFile;
  return ss.str();
}

bool envy_release_sha256_hex_is_valid(std::string_view hex) {
  if (hex.size() != 64) { return false; }
  for (char const c : hex) {
    if (util_hex_char_to_int(c) < 0) { return false; }
  }
  return true;
}

std::optional<std::string> envy_release_sums_lookup(std::string_view sums_text,
                                                    std::string_view artifact_name) {
  // An empty name would match the empty remainder of a malformed line and hand back that
  // line's hash, attesting an archive against an unrelated digest.
  if (artifact_name.empty()) { return std::nullopt; }

  auto const is_space{ [](char c) { return c == ' ' || c == '\t'; } };

  for (size_t pos{ 0 }; pos < sums_text.size();) {
    auto const eol{ sums_text.find('\n', pos) };
    auto line{
      sums_text.substr(pos, (eol == std::string_view::npos ? sums_text.size() : eol) - pos)
    };
    pos = (eol == std::string_view::npos) ? sums_text.size() : eol + 1;

    if (line.ends_with('\r')) { line.remove_suffix(1); }  // CRLF from a Windows producer
    while (!line.empty() && is_space(line.front())) { line.remove_prefix(1); }

    auto const sep{ line.find_first_of(" \t") };
    if (sep == std::string_view::npos) { continue; }

    auto const hash{ line.substr(0, sep) };
    if (!envy_release_sha256_hex_is_valid(hash)) { continue; }

    auto name{ line.substr(sep) };
    while (!name.empty() && is_space(name.front())) { name.remove_prefix(1); }
    // `sha256sum -b` and BSD's `-` mode prefix the name with '*' for binary mode.
    if (name.starts_with('*')) { name.remove_prefix(1); }

    if (name == artifact_name) { return std::string{ hash }; }
  }

  return std::nullopt;
}

std::string envy_release_load_sums(std::filesystem::path const &sums_file,
                                   std::optional<std::string> const &pinned_hex,
                                   std::string_view op) {
  auto const bytes{ util_load_file(sums_file) };

  if (pinned_hex) {
    auto const actual{ sha256(sums_file) };
    auto const actual_hex{ util_bytes_to_hex(actual.data(), actual.size()) };
    if (!hex_equal(actual_hex, *pinned_hex)) {
      std::ostringstream msg;
      msg << op << ": " << kEnvyReleaseSumsFile
          << " does not match the pinned '@envy sha256sums': expected " << *pinned_hex
          << ", got " << actual_hex
          << ". The mirror is serving a different release manifest than the one this "
             "project pinned -- update the pin deliberately, do not remove it.";
      throw_runtime_error({ msg.str() });
    }
  }

  return { reinterpret_cast<char const *>(bytes.data()), bytes.size() };
}

std::string envy_release_fetch_sums_hex(std::string_view mirror_base,
                                        std::string_view version,
                                        std::string const &op) {
  auto const url{ envy_release_sums_url(mirror_base, version) };
  auto const tmp{ platform::create_unique_temp_dir("envy-sums") };
  scoped_path_cleanup const cleanup{ tmp };
  auto const dest{ tmp / std::string{ kEnvyReleaseSumsFile } };

  auto const results{ tui_actions::fetch_tracked({ fetch_request_from_url(url, dest) },
                                                 op,
                                                 { std::string{ kEnvyReleaseSumsFile } }) };
  if (auto const *err{ std::get_if<std::string>(&results.at(0)) }) {
    throw_runtime_error({ op,
                          ": failed to download ",
                          url,
                          ": ",
                          *err,
                          "\n       envy ",
                          version,
                          " may not be published on that mirror." });
  }

  auto const text{ envy_release_load_sums(dest, std::nullopt, op) };
  if (std::ranges::none_of(kEnvyReleaseTargets, [&](envy_release_target const &t) {
        return envy_release_sums_lookup(text, envy_release_archive_name(t.os, t.arch))
            .has_value();
      })) {
    throw_runtime_error({ op, ": ", url, " answered with no envy release's sums" });
  }
  auto const hash{ sha256(dest) };
  return util_bytes_to_hex(hash.data(), hash.size());
}

void envy_release_verify_artifact(std::filesystem::path const &artifact,
                                  std::string_view artifact_name,
                                  std::string_view sums_text,
                                  std::string_view op,
                                  byte_progress_cb_t const &progress) {
  auto const expected{ envy_release_sums_lookup(sums_text, artifact_name) };
  if (!expected) {
    std::ostringstream msg;
    msg << op << ": " << kEnvyReleaseSumsFile << " lists no entry for " << artifact_name;
    throw_runtime_error({ msg.str() });
  }

  auto const actual{ sha256(artifact, progress) };
  auto const actual_hex{ util_bytes_to_hex(actual.data(), actual.size()) };
  if (!hex_equal(actual_hex, *expected)) {
    std::ostringstream msg;
    msg << op << ": " << artifact_name << " failed attestation: " << kEnvyReleaseSumsFile
        << " says " << *expected << ", downloaded bytes hash to " << actual_hex;
    throw_runtime_error({ msg.str() });
  }
}

}  // namespace envy
