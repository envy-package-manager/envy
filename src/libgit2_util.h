#pragma once

#include "util.h"

#include <git2.h>

namespace envy {

// Initializes libgit2 on first call, from any thread; call before any other libgit2 API.
// Lazy, so commands without git skip libgit2's global setup.
void libgit2_ensure();

// Bounds a connect, and any stretch with no bytes moving, by fetch_current_patience();
// libgit2 waits forever by default. Its settings are global: only while no git fetch runs.
void libgit2_set_timeouts();

// Shuts libgit2 down at scope exit, if libgit2_ensure ever initialized it.
struct libgit2_scope : unmovable {
  libgit2_scope() = default;
  ~libgit2_scope();
};

// What to do before connecting to `remote`, whose url has insteadOf applied: load CA
// certificates for http(s) off Windows, and refuse a local path that is no directory.
void libgit2_before_connect(git_remote const *remote);

// How to reach `remote`: git's http.proxy, else http(s)_proxy and no_proxy, as curl does.
// Plain http goes direct off Windows, where libgit2 connects to the host, never the proxy.
git_proxy_options libgit2_proxy_options(git_remote const *remote);

}  // namespace envy
