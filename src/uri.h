#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace envy {

enum class uri_scheme {
  S3,
  HTTP,
  HTTPS,
  FTP,
  FTPS,
  GIT,        // git://, ssh:// or user@host:path (no SSL certs needed)
  GIT_HTTPS,  // https://...*.git (SSL certs needed)
  LOCAL_FILE_ABSOLUTE,
  LOCAL_FILE_RELATIVE,
  UNKNOWN
};

struct uri_info {
  uri_scheme scheme;
  std::string canonical;
};

// `canonical` is trimmed; a file:// url's is its decoded path.
uri_info uri_classify(std::string_view value);
// `uri` as written, unless it is a relative local path: then that path under `root`.
std::string uri_anchor_local(std::string_view uri, std::filesystem::path const &root);
// The plain filename a download of `uri` is saved as, decoded; empty when it names none.
std::string uri_extract_filename(std::string_view uri);
// `path` as a file:// url that uri_classify reads back as `path`.
std::string uri_from_path(std::string_view path);
// A malformed escape is left as written.
std::string uri_percent_decode(std::string_view encoded);
bool uri_is_http_scheme(std::string_view url);
bool uri_is_https_scheme(std::string_view url);

}  // namespace envy
