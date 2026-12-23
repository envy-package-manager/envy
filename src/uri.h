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
  GIT,        // git:// or git+ssh:// (no SSL certs needed)
  GIT_HTTPS,  // https://...*.git (SSL certs needed)
  SSH,
  LOCAL_FILE_ABSOLUTE,
  LOCAL_FILE_RELATIVE,
  UNKNOWN
};

struct uri_info {
  uri_scheme scheme;
  std::string canonical;
};

uri_info uri_classify(std::string_view value);
// `uri` as written, unless it is a relative local path: then that path under `root`.
std::string uri_anchor_local(std::string_view uri, std::filesystem::path const &root);
std::string uri_extract_filename(std::string_view uri);
bool uri_is_http_scheme(std::string_view url);
bool uri_is_https_scheme(std::string_view url);

}  // namespace envy
