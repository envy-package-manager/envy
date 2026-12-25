#include "uri.h"

#include "util.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>

namespace envy {
namespace {

constexpr auto to_lower = [](unsigned char c) { return std::tolower(c); };

std::string_view trim(std::string_view value) {
  auto const first{ value.find_first_not_of(" \t\n\r\f\v") };
  if (first == std::string_view::npos) { return {}; }

  auto const last{ value.find_last_not_of(" \t\n\r\f\v") };
  return value.substr(first, last - first + 1);
}

bool istarts_with(std::string_view value, std::string_view prefix) {
  if (prefix.size() > value.size()) { return false; }
  return std::ranges::equal(prefix,
                            value | std::views::take(prefix.size()),
                            {},
                            to_lower,
                            to_lower);
}

bool iends_with(std::string_view value, std::string_view suffix) {
  if (suffix.size() > value.size()) { return false; }
  return std::ranges::equal(suffix,
                            value | std::views::drop(value.size() - suffix.size()),
                            {},
                            to_lower,
                            to_lower);
}

bool iequals(std::string_view lhs, std::string_view rhs) {
  return std::ranges::equal(lhs, rhs, {}, to_lower, to_lower);
}

// Anything else is a local path (or scp-like), whose '#', '?' and '%' are its own.
bool is_url(std::string_view value) { return value.find("://") != std::string_view::npos; }

std::string_view strip_query_and_fragment(std::string_view uri) {
  auto const pos{ uri.find_first_of("?#") };
  return pos == std::string_view::npos ? uri : uri.substr(0, pos);
}

bool looks_like_scp_uri(std::string_view uri) {
  if (is_url(uri)) { return false; }

  auto const colon{ uri.find(':') };
  if (colon == std::string_view::npos || colon + 1 >= uri.size()) { return false; }

  auto const user_host{ uri.substr(0, colon) };
  auto const at{ user_host.find('@') };

  return at != std::string_view::npos && at > 0 &&
         user_host.find('/') == std::string_view::npos;  // "a@b/c:d" is a path
}

// What follows "[user@]host:", whose host may be a [v6::address] or a [host:port].
std::string_view scp_path(std::string_view uri) {
  auto const open{ uri.find('[') };
  return uri.substr(uri.find(':', open < uri.find(':') ? uri.find(']', open) : 0) + 1);
}

bool is_drive_letter_path(std::string_view path) {
  if (path.size() < 2) { return false; }

  if (util_ascii_is_alpha(path[0]) && path[1] == ':') { return true; }
  if (path.size() < 3) { return false; }

  if ((path[0] == '/' || path[0] == '\\') && util_ascii_is_alpha(path[1]) &&
      path[2] == ':') {
    return true;
  }

  return false;
}

std::string strip_file_scheme(std::string_view uri) {
  std::string cand{ uri.substr(7) };

  if (!cand.empty() && cand[0] == '/' && cand.size() >= 3 &&
      util_ascii_is_alpha(cand[1]) && cand[2] == ':') {
    cand.erase(cand.begin());
    return cand;
  }

  if (is_drive_letter_path(cand)) { return cand; }

  if (!cand.empty() && cand[0] == '/' && cand.size() > 1 && cand[1] == '/') {
    return cand;
  }

  auto const slash{ cand.find('/') };
  if (slash == std::string::npos) { return cand; }

  std::string_view const host{ std::string_view{ cand }.substr(0, slash) };
  std::string_view const tail{ std::string_view{ cand }.substr(slash) };

  if (host.empty() || iequals(host, "localhost")) { return std::string{ tail }; }
  if (host.find(':') != std::string_view::npos) { return cand; }

  return std::string{ "//" }.append(host).append(tail);
}

}  // namespace

std::string uri_percent_decode(std::string_view encoded) {
  std::string decoded;
  decoded.reserve(encoded.size());
  for (size_t i{ 0 }; i < encoded.size(); ++i) {
    if (encoded[i] == '%' && i + 2 < encoded.size()) {
      int const high{ util_hex_char_to_int(encoded[i + 1]) };
      int const low{ util_hex_char_to_int(encoded[i + 2]) };
      if (high >= 0 && low >= 0) {
        decoded.push_back(static_cast<char>((high << 4) | low));
        i += 2;
        continue;
      }
    }
    decoded.push_back(encoded[i]);
  }
  return decoded;
}

uri_info uri_classify(std::string_view value) {
  auto canonical{ std::string{ trim(value) } };
  if (canonical.empty()) { return uri_info{ uri_scheme::UNKNOWN, std::move(canonical) }; }

  auto const path_segment{ is_url(canonical) ? strip_query_and_fragment(canonical)
                                             : std::string_view{ canonical } };

  // Always a file, whatever its suffix, and not one envy can fetch yet (#478)
  if (istarts_with(canonical, "scp://")) {
    return uri_info{ uri_scheme::UNKNOWN, std::move(canonical) };
  }

  // Always git, whatever the suffix (no SSL certs needed)
  if (istarts_with(canonical, "git://") || istarts_with(canonical, "ssh://") ||
      istarts_with(canonical, "git+ssh://") || istarts_with(canonical, "ssh+git://") ||
      looks_like_scp_uri(canonical)) {
    return uri_info{ uri_scheme::GIT, std::move(canonical) };
  }

  // HTTPS git repos (SSL certs needed)
  if (istarts_with(canonical, "https://") && iends_with(path_segment, ".git")) {
    return uri_info{ uri_scheme::GIT_HTTPS, std::move(canonical) };
  }

  // Non-git .git suffix with other schemes - treat as git protocol
  if (iends_with(path_segment, ".git")) {
    return uri_info{ uri_scheme::GIT, std::move(canonical) };
  }

  if (istarts_with(canonical, "s3://")) {
    return uri_info{ uri_scheme::S3, std::move(canonical) };
  }
  if (istarts_with(canonical, "https://")) {
    return uri_info{ uri_scheme::HTTPS, std::move(canonical) };
  }
  if (istarts_with(canonical, "http://")) {
    return uri_info{ uri_scheme::HTTP, std::move(canonical) };
  }
  if (istarts_with(canonical, "ftps://")) {
    return uri_info{ uri_scheme::FTPS, std::move(canonical) };
  }
  if (istarts_with(canonical, "ftp://")) {
    return uri_info{ uri_scheme::FTP, std::move(canonical) };
  }

  std::string local_source{};

  if (istarts_with(canonical, "file://")) {
    local_source = uri_percent_decode(strip_file_scheme(canonical));
  } else {
    if (is_url(canonical)) {
      return uri_info{ uri_scheme::UNKNOWN, std::move(canonical) };
    }
    local_source = canonical;
  }

  uri_scheme scheme{};
#ifdef _WIN32
  std::filesystem::path local_path{ local_source };

  // On Windows, paths with leading slash are absolute (mapped to current drive)
  bool has_leading_slash{ !local_source.empty() &&
                          (local_source[0] == '/' || local_source[0] == '\\') };
  scheme = (local_path.is_absolute() || has_leading_slash)
               ? uri_scheme::LOCAL_FILE_ABSOLUTE
               : uri_scheme::LOCAL_FILE_RELATIVE;

  // Only convert POSIX-style absolute paths (/path) to backslashes
  // Preserve original separators for drive letters (C:/) and UNC (\\server or //server)
  if (scheme == uri_scheme::LOCAL_FILE_ABSOLUTE && !local_path.has_root_name() &&
      has_leading_slash) {
    // This is a POSIX-style path like "/tmp" - convert to backslashes for Windows
    std::ranges::replace(local_source, '/', '\\');
  }
  // Otherwise preserve the original string as-is
#else
  scheme = std::filesystem::path{ local_source }.is_absolute()
               ? uri_scheme::LOCAL_FILE_ABSOLUTE
               : uri_scheme::LOCAL_FILE_RELATIVE;
#endif
  return uri_info{ scheme, std::move(local_source) };
}

std::string uri_anchor_local(std::string_view uri, std::filesystem::path const &root) {
  auto const info{ uri_classify(uri) };
  return info.scheme == uri_scheme::LOCAL_FILE_RELATIVE ? (root / info.canonical).string()
                                                        : std::string{ uri };
}

std::string uri_from_path(std::string_view path) {
  std::string url{ "file://" };
  for (char const c : path) {
    url += c;
    if (c == '%') { url += "25"; }
  }
  return url;
}

bool uri_is_http_scheme(std::string_view url) {
  return istarts_with(url, "http://") || istarts_with(url, "https://");
}

bool uri_is_https_scheme(std::string_view url) { return istarts_with(url, "https://"); }

std::string uri_extract_filename(std::string_view uri) {
  std::string const path{ [&] {
    if (istarts_with(uri, "file://")) {
      return uri_percent_decode(strip_file_scheme(uri));
    }
    if (is_url(uri)) { return uri_percent_decode(strip_query_and_fragment(uri)); }
    if (looks_like_scp_uri(uri)) { return std::string{ scp_path(uri) }; }
    return std::string{ uri };
  }() };

  // Split only once decoded: %2F and %5C separate too. npos + 1 is 0.
  auto name{ path.substr(path.find_last_of("/\\") + 1) };
  return name == "." || name == ".." ? std::string{} : name;
}

}  // namespace envy
