#include "util.h"

#include "platform.h"
#include "termination.h"
#include "tui.h"

#include "lzma.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>

#if defined(_WIN32)
#include <string>
#else
#include <sys/stat.h>
#endif

namespace envy {

bool util_is_safe_path_component(std::string_view s) {
  if (s.empty() || s == "." || s == "..") { return false; }
  // Strict ASCII whitelist, locale-independent (see util_ascii_is_alnum): identities
  // are deliberately ASCII-only and become cache/spec path components.
  for (char const c : s) {
    if (!util_ascii_is_alnum(c) && c != '.' && c != '-' && c != '_' && c != '@') {
      return false;
    }
  }
  return true;
}

std::string util_join(std::vector<std::string> const &parts, std::string_view sep) {
  std::string out;
  for (auto const &p : parts) { out.append(out.empty() ? "" : sep).append(p); }
  return out;
}

std::string util_bytes_to_hex(void const *data, size_t length) {
  static constexpr char hex_chars[] = "0123456789abcdef";

  auto const bytes = static_cast<unsigned char const *>(data);
  std::string result;
  result.reserve(length * 2);

  for (size_t i{}; i < length; ++i) {
    result += hex_chars[(bytes[i] >> 4) & 0xf];
    result += hex_chars[bytes[i] & 0xf];
  }

  return result;
}

std::string util_escape_json_string(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (char const ch : value) {
    switch (ch) {
      case '\\': out.append("\\\\"); break;
      case '"': out.append("\\\""); break;
      case '\b': out.append("\\b"); break;
      case '\f': out.append("\\f"); break;
      case '\n': out.append("\\n"); break;
      case '\r': out.append("\\r"); break;
      case '\t': out.append("\\t"); break;
      default:
        if (static_cast<unsigned char>(ch) < 0x20) {
          static constexpr char hex[] = "0123456789abcdef";
          out.append("\\u00");
          out.push_back(hex[(ch >> 4) & 0xF]);
          out.push_back(hex[ch & 0xF]);
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  return out;
}

int util_hex_char_to_int(char c) {
  if (c >= '0' && c <= '9') { return c - '0'; }
  if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
  if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
  return -1;
}

std::vector<unsigned char> util_hex_to_bytes(std::string const &hex) {
  if (hex.size() % 2 != 0) {
    throw_runtime_error(
        { "util_hex_to_bytes: hex string must have even length, got ", hex.size() });
  }

  std::vector<unsigned char> result;
  result.reserve(hex.size() / 2);

  for (size_t i{}; i < hex.size(); i += 2) {
    int const hi{ util_hex_char_to_int(hex[i]) };
    int const lo{ util_hex_char_to_int(hex[i + 1]) };

    if (hi < 0) {
      throw_runtime_error({ "util_hex_to_bytes: invalid character at position ", i });
    }
    if (lo < 0) {
      throw_runtime_error({ "util_hex_to_bytes: invalid character at position ", i + 1 });
    }

    result.push_back(static_cast<unsigned char>((hi << 4) | lo));
  }

  return result;
}

void file_deleter::operator()(std::FILE *file) const noexcept {
  if (file) { static_cast<void>(std::fclose(file)); }
}

file_ptr_t util_open_file(std::filesystem::path const &path, char const *mode) {
#if defined(_WIN32)
  // Convert mode string to wide string for _wfopen
  std::wstring wide_mode;
  wide_mode.reserve(std::strlen(mode));
  for (char const *p{ mode }; *p != '\0'; ++p) {
    wide_mode.push_back(static_cast<wchar_t>(*p));
  }
  return file_ptr_t{ _wfopen(path.c_str(), wide_mode.c_str()) };
#else
  return file_ptr_t{ std::fopen(path.c_str(), mode) };
#endif
}

bool util_iequals_ascii(std::string_view a, std::string_view b) {
  return std::ranges::equal(a, b, [](char x, char y) {
    return std::tolower(static_cast<unsigned char>(x)) ==
           std::tolower(static_cast<unsigned char>(y));
  });
}

std::string util_lower_ascii(std::string_view s) {
  std::string out{ s };
  std::ranges::transform(out, out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

std::string util_read_file_or_empty(std::filesystem::path const &path) {
  std::ifstream in{ path, std::ios::binary };
  if (!in) { return {}; }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::vector<unsigned char> util_load_file(std::filesystem::path const &path) {
  // Linux opens a directory and puts its end at 2^63-1: a bad_alloc naming nothing.
  if (std::error_code ec; std::filesystem::is_directory(path, ec)) {
    throw_runtime_error({ "util_load_file: is a directory: ", path });
  }

  auto file{ util_open_file(path, "rb") };
  if (!file) { throw_runtime_error({ "util_load_file: failed to open file: ", path }); }

  // Get file size
  if (std::fseek(file.get(), 0, SEEK_END) != 0) {
    throw_runtime_error({ "util_load_file: failed to seek to end: ", path });
  }

  long const file_size{ std::ftell(file.get()) };
  if (file_size < 0) {
    throw_runtime_error({ "util_load_file: failed to get file size: ", path });
  }

  if (std::fseek(file.get(), 0, SEEK_SET) != 0) {
    throw_runtime_error({ "util_load_file: failed to seek to start: ", path });
  }

  // Read entire file
  std::vector<unsigned char> buffer(static_cast<size_t>(file_size));
  if (file_size > 0) {
    size_t const bytes_read{ std::fread(buffer.data(), 1, buffer.size(), file.get()) };
    if (bytes_read != buffer.size()) {
      throw_runtime_error({ "util_load_file: failed to read entire file: ", path });
    }
  }

  return buffer;
}

std::filesystem::path util_temp_sibling(std::filesystem::path const &target,
                                        std::string_view tag) {
  static std::atomic<std::uint64_t> s_seq{ 0 };
  return target.parent_path() /
         (std::string{ kUtilTempPrefix } + std::string{ tag } +
          std::to_string(platform::get_process_id()) + "." + std::to_string(s_seq++));
}

void util_write_file(std::filesystem::path const &path,
                     std::string_view content,
                     util_file_mode mode) {
  namespace fs = std::filesystem;
  // Exclusive create: a file or symlink already at the temp name is skipped, never
  // truncated or followed. The name omits the destination's, so it never nears NAME_MAX.
  file_ptr_t file;
  scoped_path_cleanup temp{ [&] {
    for (int attempt{ 0 }; attempt < 64; ++attempt) {
      fs::path p{ util_temp_sibling(path) };
      if (file = util_open_file(p, "wbx"); file) { return p; }
      if (errno != EEXIST) { break; }
    }
    throw_system_error(errno,
                       std::generic_category(),
                       { "util_write_file: no temp file for ", path });
  } };

  int err{ 0 };  // the first failure's errno; fclose flushes, so a full disk shows there
  if (std::fwrite(content.data(), 1, content.size(), file.get()) != content.size()) {
    err = errno;
  }
#ifndef _WIN32
  // Before the rename: the file never appears with the wrong mode.
  if (int const fd{ ::fileno(file.get()) }; !err && mode == util_file_mode::EXECUTABLE) {
    struct stat st{};
    if (::fstat(fd, &st) != 0 ||
        ::fchmod(fd, (st.st_mode & 07777) | S_IXUSR | S_IXGRP | S_IXOTH) != 0) {
      err = errno;
    }
  } else if (!err && mode == util_file_mode::OWNER_ONLY && ::fchmod(fd, 0600) != 0) {
    err = errno;
  }
#else
  static_cast<void>(mode);
#endif
  if (std::fclose(file.release()) != 0 && !err) { err = errno; }

  std::error_code ec{ err, std::generic_category() };
  if (!ec) { fs::rename(temp.path(), path, ec); }
  if (ec) {
    throw_system_error(ec.value(),
                       ec.category(),
                       { "util_write_file: cannot write ", path });
  }
  temp.release();
}

void util_retry_refused(function_ref<void()> write) {
  constexpr int kTries{ 8 };
  for (int attempt{ 1 };; ++attempt) {
    try {
      return write();
    } catch (std::system_error const &e) {
      if (e.code() != std::errc::permission_denied || attempt == kTries) { throw; }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{ attempt });
  }
}

void err_part::append_to(std::string &out) const {
  switch (kind_) {
    case kind::CSTR: out += cstr_; break;
    case kind::STR: out += *str_; break;
    case kind::VIEW: out += view_; break;
    case kind::PATH: out += path_->string(); break;
    case kind::INT: out += std::to_string(static_cast<long long>(uint_)); break;
    case kind::UINT: out += std::to_string(uint_); break;
  }
}

namespace {

std::string join_parts(std::initializer_list<err_part> parts) {
  std::string out;
  for (auto const &p : parts) { p.append_to(out); }
  return out;
}

}  // namespace

void throw_runtime_error(std::initializer_list<err_part> parts) {
  throw std::runtime_error(join_parts(parts));
}

void throw_system_error(int ev,
                        std::error_category const &cat,
                        std::initializer_list<err_part> parts) {
  throw std::system_error(ev, cat, join_parts(parts));
}

void util_throw_bad_variant_access() { throw std::bad_variant_access{}; }

void util_sort_order(std::vector<std::size_t> &order,
                     function_ref<bool(std::size_t, std::size_t)> less) {
  std::iota(order.begin(), order.end(), std::size_t{ 0 });
  std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
    return less(a, b) || (!less(b, a) && a < b);
  });
}

std::string util_unpack_resource(packed_resource const &res) {
  if (!res.size) { return {}; }
  std::string out(res.offset + res.size, '\0');
  lzma_stream strm{};
  if (lzma_stream_decoder(&strm, UINT64_MAX, 0) != LZMA_OK) {
    throw_runtime_error({ "util_unpack_resource: decoder init failed" });
  }
  strm.next_in = res.pack;
  strm.avail_in = res.pack_size;
  strm.next_out = reinterpret_cast<std::uint8_t *>(out.data());
  strm.avail_out = out.size();
  lzma_ret ret{ LZMA_OK };
  while (strm.avail_out && ret == LZMA_OK) { ret = lzma_code(&strm, LZMA_FINISH); }
  lzma_end(&strm);
  // Decoding stops at this resource's end; running dry or failing first means corruption.
  if (strm.avail_out) { throw_runtime_error({ "util_unpack_resource: corrupt pack" }); }
  out.erase(0, res.offset);
  return out;
}

std::string util_format_bytes(std::uint64_t bytes) {
  static constexpr std::array<char const *, 5> kUnits{ "B", "KB", "MB", "GB", "TB" };

  double value{ static_cast<double>(bytes) };
  std::size_t unit{ 0 };

  while (value >= 1024.0 && unit + 1 < kUnits.size()) {
    value /= 1024.0;
    ++unit;
  }

  if (unit == 0) { return std::to_string(static_cast<std::uint64_t>(value)) + "B"; }

  std::ostringstream oss;
  oss.setf(std::ios::fixed, std::ios::floatfield);
  oss << std::setprecision(2) << value << kUnits[unit];
  return oss.str();
}

std::string util_normalized_path(std::filesystem::path path) {
  return path.make_preferred().string();
}

std::string util_path_to_utf8(std::filesystem::path const &path) {
  auto const u8{ path.u8string() };
  return { u8.begin(), u8.end() };
}

std::filesystem::path util_path_from_utf8(std::string_view utf8) {
  return std::u8string{ utf8.begin(), utf8.end() };
}

std::string util_path_with_separator(std::filesystem::path const &path) {
  std::string result{ util_normalized_path(path) };
  if (result.empty()) { return result; }

  // Normalized, so the only separator that can already be trailing is the preferred
  // one; anything else is a literal character in a filename.
  char const sep{ static_cast<char>(std::filesystem::path::preferred_separator) };
  if (result.back() != sep) { result += sep; }

  return result;
}

std::filesystem::path util_absolute_path(std::filesystem::path const &relative,
                                         std::filesystem::path const &anchor) {
  if (relative.is_absolute()) {
    throw_runtime_error({ "util_absolute_path: path must be relative, got: ", relative });
  }
  if (!anchor.is_absolute()) {
    throw_runtime_error({ "util_absolute_path: anchor must be absolute, got: ", anchor });
  }
  return (anchor / relative).lexically_normal();
}

std::filesystem::path util_canonical_path(std::filesystem::path const &path) {
  namespace fs = std::filesystem;
  fs::path const abs{ fs::absolute(path) };
  std::error_code ec;
  fs::path const canonical{ fs::weakly_canonical(abs, ec) };
  return ec ? abs : canonical;
}

std::filesystem::path util_canonical_path_keep_leaf(std::filesystem::path const &path) {
  std::filesystem::path const abs{ [&] {
    auto const p{ std::filesystem::absolute(path).lexically_normal() };
    return p.has_filename() ? p : p.parent_path();  // "dir/" names dir
  }() };
  return util_canonical_path(abs.parent_path()) / abs.filename();
}

std::optional<std::filesystem::path> util_path_inside(std::filesystem::path const &path,
                                                      std::filesystem::path const &root) {
  if (root.empty()) { return std::nullopt; }
  auto rel{ util_canonical_path_keep_leaf(path).lexically_relative(
      util_canonical_path(root)) };
  if (rel.empty() || *rel.begin() == "..") { return std::nullopt; }
  return rel;
}

std::string util_flatten_script_with_semicolons(std::string_view script) {
  if (script.empty()) { return {}; }

  std::string result;
  result.reserve(script.size());

  bool need_semicolon{ false };  // True if we need to emit "; " before next content
  bool in_whitespace{ false };   // True if we've seen whitespace since last content
  bool have_content{ false };    // True if current line has any content

  for (std::size_t i{ 0 }; i < script.size(); ++i) {
    char const c{ script[i] };

    if (c == '\n' || c == '\r') {
      if (i + 1 < script.size()) {
        char const next{ script[i + 1] };
        if ((c == '\r' && next == '\n') || (c == '\n' && next == '\r')) { ++i; }
      }

      if (have_content) {
        need_semicolon = true;
        have_content = false;
      }
      in_whitespace = false;
    } else if (c == ' ' || c == '\t') {
      // Mark that we're in whitespace, but don't emit yet
      if (have_content) { in_whitespace = true; }
    } else {
      if (need_semicolon) {
        result += "; ";
        need_semicolon = false;
        in_whitespace = false;
      } else if (in_whitespace) {
        result += ' ';
        in_whitespace = false;
      }
      result += c;
      have_content = true;
    }
  }

  // Trim trailing "; " and whitespace
  while (!result.empty()) {
    std::size_t const len{ result.size() };
    if (len >= 2 && result[len - 2] == ';' && result[len - 1] == ' ') {
      result.resize(len - 2);
    } else if (result.back() == ' ' || result.back() == '\t') {
      result.pop_back();
    } else {
      break;
    }
  }

  return result;
}

namespace {

// Normalize path separators to forward slashes for comparison
std::string normalize_slashes(std::string_view path) {
  std::string result{ path };
  for (char &c : result) {
    if (c == '\\') { c = '/'; }
  }
  return result;
}

// Check if token ends with product path (after a path separator)
// Returns product name if matched, empty string otherwise
std::string match_product_suffix(std::string_view token, product_map_t const &products) {
  if (products.empty()) { return {}; }

  std::string const normalized_token{ normalize_slashes(token) };

  for (auto const &[name, path] : products) {
    if (path.empty()) { continue; }

    std::string const normalized_path{ normalize_slashes(path) };

    // Check for exact match
    if (normalized_token == normalized_path) { return name; }

    // Check for suffix match: token ends with /path or \path
    std::string const suffix{ "/" + normalized_path };
    if (normalized_token.size() > suffix.size() &&
        normalized_token.substr(normalized_token.size() - suffix.size()) == suffix) {
      return name;
    }
  }

  return {};
}

// Simplify a single path-like value (used for both standalone tokens and RHS of key=value)
// Returns simplified string, or empty if no simplification possible
std::string simplify_path_value(std::string_view value,
                                std::string const &normalized_cache_root,
                                product_map_t const &products) {
  // Try product match first
  std::string const product_name{ match_product_suffix(value, products) };
  if (!product_name.empty()) { return product_name; }

  // Try cache_root prefix detection
  if (!normalized_cache_root.empty()) {
    std::string const normalized_value{ normalize_slashes(value) };

    bool const is_cache_path{ [&] {
      if (normalized_value.size() > normalized_cache_root.size() &&
          normalized_value.substr(0, normalized_cache_root.size()) ==
              normalized_cache_root) {
        return normalized_value[normalized_cache_root.size()] == '/';
      }
      return normalized_value == normalized_cache_root;
    }() };

    if (is_cache_path) {
      std::filesystem::path value_path{ value };
      // Handle trailing slash: /foo/bar/ has empty filename(), use parent's filename
      if (value_path.filename().empty()) { value_path = value_path.parent_path(); }
      return value_path.filename().string();
    }
  }

  return {};
}

}  // namespace

std::string util_simplify_cache_paths(std::string_view command,
                                      std::filesystem::path const &cache_root,
                                      product_map_t const &products) {
  if (command.empty()) { return std::string{ command }; }

  std::string const cache_root_str{ cache_root.empty() ? "" : cache_root.string() };
  std::string const normalized_cache_root{ normalize_slashes(cache_root_str) };
  std::string result;
  result.reserve(command.size());

  auto const is_separator = [](char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ';';
  };

  std::size_t pos{ 0 };
  while (pos < command.size()) {
    while (pos < command.size() && is_separator(command[pos])) {
      result += command[pos];
      ++pos;
    }

    if (pos >= command.size()) { break; }

    // Extract token (sequence until separator)
    std::size_t const token_start{ pos };
    while (pos < command.size() && !is_separator(command[pos])) { ++pos; }

    std::string_view const token{ command.data() + token_start, pos - token_start };

    // Check for key=value pattern and process RHS separately
    auto const eq_pos{ token.find('=') };
    if (eq_pos != std::string_view::npos && eq_pos > 0 && eq_pos < token.size() - 1) {
      std::string_view const key{ token.substr(0, eq_pos + 1) };  // Include '='
      std::string_view const value{ token.substr(eq_pos + 1) };

      if (std::string const simplified{
              simplify_path_value(value, normalized_cache_root, products) };
          !simplified.empty()) {
        result.append(key.data(), key.size());
        result += simplified;
        continue;
      }
    }

    // Try to simplify the whole token
    if (std::string const simplified{
            simplify_path_value(token, normalized_cache_root, products) };
        !simplified.empty()) {
      result += simplified;
      continue;
    }

    result.append(token.data(), token.size());
  }

  return result;
}

std::optional<parsed_archive_filename> util_parse_archive_filename(std::string_view stem) {
  // From the right: no field there holds a '-', while a revision may.
  auto const take_last{ [&] {
    auto const dash{ stem.rfind('-') };
    if (dash == std::string_view::npos) { return std::string{}; }
    std::string field{ stem.substr(dash + 1) };
    stem = stem.substr(0, dash);
    return field;
  } };
  std::string const hash_prefix{ take_last() };
  std::string const blake3_tag{ take_last() };
  std::string const arch{ take_last() };
  std::string const platform{ take_last() };
  // A browser's "<name> (1)" must not pass for the hash of some other package.
  bool const hash_ok{ !hash_prefix.empty() &&
                      hash_prefix.find_first_not_of("0123456789abcdef") ==
                          std::string::npos };
  auto const at_pos{ stem.find('@') };
  if (platform.empty() || arch.empty() || blake3_tag != "blake3" || !hash_ok ||
      at_pos == std::string_view::npos) {
    return std::nullopt;
  }

  // A DISPLAY label sits between name and '@'; '~' never occurs in an identity.
  auto const tilde_pos{ stem.substr(0, at_pos).find('~') };
  bool const labelled{ tilde_pos != std::string_view::npos };
  std::string const label{ labelled ? stem.substr(tilde_pos + 1, at_pos - tilde_pos - 1)
                                    : std::string_view{} };
  if (labelled && label.empty()) { return std::nullopt; }
  std::string const identity{ std::string{
                                  stem.substr(0, labelled ? tilde_pos : at_pos) } +
                              std::string{ stem.substr(at_pos) } };

  return parsed_archive_filename{ identity, label, platform, arch, hash_prefix };
}

bool util_platform_matches(std::vector<std::string> const &constraints,
                           std::string_view target_os,
                           std::string_view target_arch) {
  if (constraints.empty()) { return true; }
  std::string const os_arch{ std::string(target_os) + "-" + std::string(target_arch) };
  for (auto const &c : constraints) {
    if (c == target_os || c == os_arch) { return true; }
  }
  return false;
}

std::vector<std::string> util_platform_intersect(std::vector<std::string> const &a,
                                                 std::vector<std::string> const &b) {
  if (a.empty()) { return b; }
  if (b.empty()) { return a; }
  // An OS entry (no '-') covers "os-<arch>"; an OS-arch entry covers only itself, since
  // its arch is everything after the '-'.
  auto const covers{ [](std::string const &broad, std::string const &narrow) {
    return narrow == broad || (broad.find('-') == std::string::npos &&
                               narrow.starts_with(broad) && narrow[broad.size()] == '-');
  } };
  std::vector<std::string> result;
  for (auto const &v : a) {
    for (auto const &w : b) {
      if (std::string const *const kept{ covers(v, w)   ? &w
                                         : covers(w, v) ? &v
                                                        : nullptr };
          kept && std::ranges::find(result, *kept) == result.end()) {
        result.push_back(*kept);
      }
    }
  }
  return result.empty() ? std::vector<std::string>{ kPlatformNone } : result;
}

bool util_platform_matches_platform_id(std::vector<std::string> const &constraints,
                                       platform_id plat) {
  if (constraints.empty()) { return true; }
  for (auto const &c : constraints) {
    // Extract OS portion (before first '-' or entire string)
    auto const dash{ c.find('-') };
    std::string_view const os{ dash != std::string::npos
                                   ? std::string_view(c).substr(0, dash)
                                   : std::string_view(c) };
    if (plat == platform_id::POSIX && (os == "darwin" || os == "linux")) { return true; }
    if (plat == platform_id::WINDOWS && os == "windows") { return true; }
  }
  return false;
}

std::optional<std::vector<platform_id>> util_parse_platforms(std::string_view value) {
  if (value == "posix") { return std::vector{ platform_id::POSIX }; }
  if (value == "windows") { return std::vector{ platform_id::WINDOWS }; }
  if (value == "all") { return std::vector{ platform_id::POSIX, platform_id::WINDOWS }; }
  return std::nullopt;
}

void util_apply_script_eol(std::string &script, platform_id plat) {
  if (plat != platform_id::WINDOWS) { return; }  // embed_resources NORMALIZE_EOL: LF in
  for (size_t pos{ script.find('\n') }; pos != std::string::npos;
       pos = script.find('\n', pos + 1)) {
    if (pos && script[pos - 1] == '\r') { continue; }  // idempotent: never "\r\r\n"
    script.insert(pos++, 1, '\r');
  }
}

script_write util_write_if_changed(std::filesystem::path const &path,
                                   std::string_view content,
                                   util_file_mode mode) {
  auto const existing{ util_read_file_or_empty(path) };
  // Same bytes, no owner +x: a POSIX script committed from Windows. Mode bits, not
  // access(2), which a deny ACL or noexec mount fails on every run.
  auto const has_exec_bit{ [&] {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto const perms{ fs::status(path, ec).permissions() };
    return !ec && (perms & fs::perms::owner_exec) != fs::perms::none;
  } };
  if (existing == content && (mode != util_file_mode::EXECUTABLE || has_exec_bit())) {
    return script_write::UNCHANGED;
  }
  util_write_file(path, content, mode);
  return existing.empty() ? script_write::CREATED : script_write::UPDATED;
}

script_write util_write_script(std::filesystem::path const &path,
                               std::string content,
                               platform_id plat) {
  util_apply_script_eol(content, plat);
  // A WINDOWS-target script is data on a POSIX host -- cross-deploying one and then
  // marking it executable only invites the shell to try to run a batch file.
  return util_write_if_changed(
      path,
      content,
      plat == platform_id::WINDOWS ? util_file_mode::DEFAULT : util_file_mode::EXECUTABLE);
}

scoped_path_cleanup::scoped_path_cleanup(std::filesystem::path path)
    : scoped_path_cleanup{ [&] { return std::move(path); } } {}

scoped_path_cleanup::scoped_path_cleanup(function_ref<std::filesystem::path()> create)
    : path_{ termination_list_temp(create, slot_) } {}

scoped_path_cleanup::~scoped_path_cleanup() { cleanup(); }

void scoped_path_cleanup::reset(std::filesystem::path path) {
  cleanup();
  path_ = termination_list_temp([&] { return std::move(path); }, slot_);
}

void scoped_path_cleanup::cleanup() {
  if (path_.empty()) { return; }
  static_cast<void>(platform::remove_all_with_retry(path_));  // a file or a whole tree
  release();
}

void scoped_path_cleanup::release() {
  termination_unlist_temp(std::exchange(slot_, nullptr));
  path_.clear();
}

}  // namespace envy
