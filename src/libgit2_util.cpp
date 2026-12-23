#include "libgit2_util.h"
#include "trace.h"
#include "uri.h"

#include <git2.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>

#ifndef _WIN32
#include <sys/stat.h>

#include <filesystem>
#include <vector>
#endif

#ifdef __APPLE__
#include "ssl_certs_macos.h"

#include <unistd.h>
#endif

#include "util.h"

namespace envy {

#ifndef _WIN32
namespace {

std::once_flag g_ssl_certs_once;
bool g_ssl_certs_configured{ false };
std::unique_ptr<scoped_path_cleanup> g_ssl_cert_file_cleanup;

#ifdef __APPLE__
// Write certificate bundle to temp file with unique name via mkstemp.
// Returns scoped_path_cleanup that owns the temp file.
std::unique_ptr<scoped_path_cleanup> write_cert_bundle(
    std::vector<unsigned char> const &cert_data) {
  std::string path{
    (std::filesystem::temp_directory_path() / "envy-ca-certs-XXXXXX").string()
  };

  int const fd{ ::mkstemp(path.data()) };
  if (fd == -1) {
    throw_runtime_error({ "Failed to create temp file for CA certificates" });
  }

  // Immediately register cleanup so file is deleted even if fdopen/fwrite fails
  auto cleanup = std::make_unique<scoped_path_cleanup>(path);

  FILE *raw_file = ::fdopen(fd, "wb");
  if (!raw_file) {
    ::close(fd);
    throw_runtime_error({ "Failed to open temp file for CA certificates" });
  }
  file_ptr_t file{ raw_file };

  if (std::fwrite(cert_data.data(), 1, cert_data.size(), file.get()) != cert_data.size()) {
    throw_runtime_error({ "Failed to write CA certificates to temp file" });
  }

  return cleanup;
}

void configure_ssl_certs_macos() {
  auto cert_data{ extract_system_ca_certs() };
  auto cleanup{ write_cert_bundle(cert_data) };
  auto const &cert_path = cleanup->path();

  if (git_libgit2_opts(GIT_OPT_SET_SSL_CERT_LOCATIONS, cert_path.c_str(), nullptr) < 0) {
    throw_runtime_error({ "Failed to configure libgit2 SSL certificate location" });
  }

  // Transfer ownership to global only after success
  g_ssl_cert_file_cleanup = std::move(cleanup);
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

  // libgit2 waits on a silent server forever by default. Bound it as curl and WinINet are:
  // a connect, and any stretch with no bytes moving. ENVY_GIT_TIMEOUT_MS is for tests.
  // Windows https (WinHTTP) takes them only through libgit2_https_transport_patch.
  int const timeout_ms{ [] {
    char const *val{ std::getenv("ENVY_GIT_TIMEOUT_MS") };
    char *end{ nullptr };
    long const parsed{ val && *val ? std::strtol(val, &end, 10) : 0 };
    return (end && *end == '\0' && parsed > 0 && parsed <= 3600000)
               ? static_cast<int>(parsed)
               : 60000;
  }() };
  if (git_libgit2_opts(GIT_OPT_SET_SERVER_CONNECT_TIMEOUT, std::min(timeout_ms, 30000)) ||
      git_libgit2_opts(GIT_OPT_SET_SERVER_TIMEOUT, timeout_ms)) {
    git_libgit2_shutdown();
    throw_runtime_error({ "Failed to set libgit2 network timeouts" });
  }
  g_initialized = true;
  ENVY_TRACE(libgit2_init,
             "",
             .duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
}

}  // namespace

void libgit2_ensure() { std::call_once(g_init_once, init); }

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

void libgit2_ca_certs_for(std::string_view url) {
  libgit2_ensure();
#ifdef _WIN32
  (void)url;  // WinHTTP uses the system store
#else
  if (!uri_is_http_scheme(url)) { return; }  // http or https
  ensure_ssl_certs_configured();
  if (uri_is_https_scheme(url) && !g_ssl_certs_configured) {
    throw_runtime_error(
        { "No CA certificate bundle found. Install ca-certificates package." });
  }
#endif
}

}  // namespace envy
