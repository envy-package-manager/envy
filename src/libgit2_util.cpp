#include "libgit2_util.h"

#include "fetch_error.h"
#include "fetch_git.h"
#include "trace.h"
#include "uri.h"

#include <git2.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#ifdef __APPLE__
#include "ssl_certs_macos.h"
#endif

#include "util.h"

namespace envy {

#ifndef _WIN32
namespace {

std::once_flag g_ssl_certs_once;
bool g_ssl_certs_configured{ false };

#ifdef __APPLE__
// libgit2 takes certificates only from a path, and reads them before it returns.
void configure_ssl_certs_macos() {
  auto const certs{ extract_system_ca_certs() };
  file_ptr_t const file{ std::tmpfile() };  // unlinked already: no signal can leave it
  if (!file || std::fwrite(certs.data(), 1, certs.size(), file.get()) != certs.size() ||
      std::fflush(file.get()) != 0) {
    throw_runtime_error(
        { "Failed to write CA certificates to a temp file: ", std::strerror(errno) });
  }
  auto const path{ "/dev/fd/" + std::to_string(::fileno(file.get())) };
  if (git_libgit2_opts(GIT_OPT_SET_SSL_CERT_LOCATIONS, path.c_str(), nullptr) < 0) {
    throw_runtime_error({ "Failed to configure libgit2 SSL certificate location" });
  }
  g_ssl_certs_configured = true;
}
#else
// Linux: probe standard CA bundle locations
void configure_ssl_certs_linux() {
  static constexpr char const *ca_paths[] = {
    "/etc/ssl/certs/ca-certificates.crt",  // Debian/Ubuntu
    "/etc/pki/tls/certs/ca-bundle.crt",    // RHEL/CentOS/Fedora
    "/etc/ssl/ca-bundle.pem",              // OpenSUSE
    "/etc/pki/tls/cacert.pem",             // OpenELEC
  };

  struct stat st;
  for (auto const *path : ca_paths) {
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
      if (git_libgit2_opts(GIT_OPT_SET_SSL_CERT_LOCATIONS, path, nullptr) == 0) {
        g_ssl_certs_configured = true;
        return;
      }
    }
  }
}
#endif

void ensure_ssl_certs_configured() {
  std::call_once(g_ssl_certs_once, [] {
#ifdef __APPLE__
    configure_ssl_certs_macos();
#else
    configure_ssl_certs_linux();
#endif
  });
}

}  // namespace
#endif

namespace {

std::once_flag g_init_once;
std::atomic<bool> g_initialized{ false };

void init() {
  auto const start{ std::chrono::steady_clock::now() };
  if (git_libgit2_init() < 0) { throw_runtime_error({ "Failed to initialize libgit2" }); }

  g_initialized = true;
  libgit2_set_timeouts();
  ENVY_TRACE(libgit2_init,
             "",
             .duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
}

}  // namespace

void libgit2_ensure() { std::call_once(g_init_once, init); }

// Windows https (WinHTTP) takes them only through libgit2_https_transport_patch.
void libgit2_set_timeouts() {
  if (!g_initialized) { return; }
  auto const [connect, silence]{ fetch_current_patience() };
  int const connect_ms{ static_cast<int>(std::chrono::milliseconds{ connect }.count()) };
  int const timeout_ms{ [&] {
    char const *val{ std::getenv("ENVY_GIT_TIMEOUT_MS") };  // for tests
    char *end{ nullptr };
    long const parsed{ val && *val ? std::strtol(val, &end, 10) : 0 };
    return (end && *end == '\0' && parsed > 0 && parsed <= 3600000)
               ? static_cast<int>(parsed)
               : static_cast<int>(std::chrono::milliseconds{ silence }.count());
  }() };
  // Never refused: they only store a number that is not negative.
  git_libgit2_opts(GIT_OPT_SET_SERVER_CONNECT_TIMEOUT, std::min(timeout_ms, connect_ms));
  git_libgit2_opts(GIT_OPT_SET_SERVER_TIMEOUT, timeout_ms);
}

libgit2_scope::~libgit2_scope() {
  if (g_initialized) { git_libgit2_shutdown(); }
}

git_proxy_options libgit2_proxy_options(git_remote const *remote) {
  git_proxy_options o;
  git_proxy_options_init(&o, GIT_PROXY_OPTIONS_VERSION);
#ifdef _WIN32
  static_cast<void>(remote);
  o.type = GIT_PROXY_AUTO;
#else
  char const *const url{ git_remote_url(remote) };  // after insteadOf
  if (url && uri_is_https_scheme(url)) { o.type = GIT_PROXY_AUTO; }
#endif
  return o;
}

void libgit2_before_connect(git_remote const *remote) {
  char const *const raw{ git_remote_url(remote) };
  std::string_view const url{ raw ? raw : "" };
  std::error_code ec;
  if (git_url_is_local(url) && !url.starts_with("file://") &&
      !std::filesystem::is_directory(url, ec)) {  // to libgit2, an unknown url protocol
    throw fetch_error(fetch_error_kind::LOCAL,
                      "no git repository at " + std::string{ url });
  }
#ifndef _WIN32  // WinHTTP uses the system store
  if (!uri_is_http_scheme(url)) { return; }
  ensure_ssl_certs_configured();  // for http too, which may redirect to https
  if (uri_is_https_scheme(url) && !g_ssl_certs_configured) {
    throw_runtime_error(
        { "No CA certificate bundle found. Install ca-certificates package." });
  }
#endif
}

}  // namespace envy
