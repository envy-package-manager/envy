#include "phase_check.h"

#include "blake3_util.h"
#include "cache.h"
#include "engine.h"
#include "pkg.h"
#include "pkg_cfg.h"
#include "product_expand.h"
#include "trace.h"
#include "tui.h"
#include "tui_actions.h"
#include "util.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace envy {

namespace {

// Compute hash and perform cache lookup. The Lua state is locked only to read
// PLATFORM/ARCH and released before ensure_pkg: ensure_pkg acquires the cache
// entry's file lock, and holding p->lua across that would invert the lock order
// taken by later phases (cache lock, then p->lua).
cache::ensure_result compute_hash_and_lookup_cache(pkg *p) {
  p->canonical_identity_hash = pkg_cache_hash(*p);
  std::string const hash_prefix{ p->canonical_identity_hash.substr(0, 16) };

  auto const [platform, arch]{ [&] {
    auto const lua_acc{ p->lua.lock() };
    sol::state_view lua{ *lua_acc };
    return std::pair{ lua["envy"]["PLATFORM"].get<std::string>(),
                      lua["envy"]["ARCH"].get<std::string>() };
  }() };

  return p->cache_ptr->ensure_pkg(
      p->cfg->identity,
      p->display,
      platform,
      arch,
      hash_prefix,
      tui_actions::lock_wait_spinner(p->tui_section, p->cfg->identity, p->cfg->identity));
}

// BLAKE3("identity{opts}|dep_hash|..."), dependency hashes sorted: whatever any edge
// resolved to, however deep, reaches every dependent. `memo` spares diamonds a rewalk.
std::string const &cache_hash(pkg const &p,
                              std::unordered_map<pkg const *, std::string> &memo) {
  if (auto const it{ memo.find(&p) }; it != memo.end()) { return it->second; }
  std::vector<pkg const *> const deps{ [&] {  // snapshot: never nest two deps_mutexes
    std::vector<pkg const *> out;
    std::lock_guard const deps_lock(p.deps_mutex);
    for (auto const &[_, dep] : p.dependencies) { out.push_back(dep.p); }
    return out;
  }() };
  std::vector<std::string> dep_hashes;
  for (pkg const *d : deps) { dep_hashes.push_back(cache_hash(*d, memo)); }
  util_sort(dep_hashes);

  std::string key{ p.cfg->format_key() };
  for (auto const &h : dep_hashes) { key += '|' + h; }
  auto const digest{ blake3_hash(key.data(), key.size()) };
  return memo.emplace(&p, util_bytes_to_hex(digest.data(), 32)).first->second;
}

}  // namespace

std::string pkg_cache_hash(pkg const &p) {
  std::unordered_map<pkg const *, std::string> memo;
  return cache_hash(p, memo);
}

namespace {

// Checks string verbs' {{ }} before fetch. Skips bootstrap-closure members, which reach
// check before their dependencies load.
void check_verb_products(pkg *p) {
  if (std::ranges::any_of(kAllClosures, [&](pkg_closure k) { return p->in_closure(k); })) {
    return;
  }
  auto const shell{ pkg_known_shell(p) };  // nullopt: shell rules checked at run time
  auto const lua_acc{ p->lua.lock() };
  sol::state_view lua{ *lua_acc };
  for (auto const &[verb, phase] : { std::pair{ "STAGE", pkg_phase::pkg_stage },
                                     std::pair{ "BUILD", pkg_phase::pkg_build },
                                     std::pair{ "INSTALL", pkg_phase::pkg_install } }) {
    sol::object const text{ lua[verb] };
    if (text.is<std::string>()) {
      product_expand_check(p,
                           phase,
                           text.as<std::string>(),
                           p->cfg->identity + " " + verb,
                           shell);
    }
  }
}

}  // namespace

void run_check_phase(pkg *p, engine &eng) {
  phase_trace_scope const phase_scope{ p->cfg->identity,
                                       pkg_phase::pkg_check,
                                       std::chrono::steady_clock::now() };

  // User-managed packages do all their work in check-gated SETUP pairs; the
  // shared cache holds nothing for them, so there is nothing to look up.
  if (p->type != pkg_type::CACHE_MANAGED) { return; }

  auto cache_result{ compute_hash_and_lookup_cache(p) };

  if (cache_result.lock) {  // Cache miss
    p->lock = std::move(cache_result.lock);
    check_verb_products(p);  // after the cache lock, matching phase lock order
    tui::debug("check: miss — building");
  } else {  // Cache hit - store pkg_path, no lock means subsequent phases skip
    p->pkg_path = cache_result.pkg_path;
    p->was_cache_hit = true;
    tui::debug("check: hit at %s — skipping build",
               cache_result.pkg_path.string().c_str());
  }
}

}  // namespace envy
