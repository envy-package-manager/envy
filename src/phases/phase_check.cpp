#include "phase_check.h"

#include "blake3_util.h"
#include "cache.h"
#include "engine.h"
#include "package_depot.h"
#include "pkg.h"
#include "pkg_cfg.h"
#include "pkg_env.h"
#include "product_expand.h"
#include "trace.h"
#include "tui.h"
#include "util.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace envy {

namespace {

using hash_memo = std::vector<std::pair<pkg const *, std::string>>;  // spares diamonds

std::string cache_hash(pkg const &p, hash_memo &memo);  // memo: then p and all below it

// Waits for what a miss may need that builds other packages: the depot index, a verb's
// shell. Before the entry's lock: another envy may hold theirs while waiting for this one.
// `build`: the depot's archive turned out to be no payload.
void await_other_builds(pkg *p,
                        engine &eng,
                        hash_memo const &closure,
                        std::string const &platform,
                        std::string const &arch,
                        std::string const &hash_prefix,
                        bool build) {
  p->depot = eng.depot_index_for(p);  // null for a depot-bootstrap member
  bool const hit{ !build && p->depot &&
                  p->depot->find(p->cfg->identity, platform, arch, hash_prefix) };
  // p waits for its dependencies' pairs with its lock held, and one may run a script here.
  bool const pair_below{ std::ranges::any_of(closure, [p](auto const &member) {
    pkg const &q{ *member.first };
    std::lock_guard const deps_lock(q.deps_mutex);
    auto const runs{ [&](auto const &self, std::string const &name) -> bool {
      auto const it{ q.setup_pairs.find(name) };
      return it != q.setup_pairs.end() &&
             (util_platform_matches(it->second.platforms,
                                    platform::os_name(),
                                    platform::arch_name()) ||
              std::ranges::any_of(it->second.depends,
                                  [&](auto const &dep) { return self(self, dep); }));
    } };
    return &q != p && std::ranges::any_of(q.setup_selected, [&](auto const &name) {
      return runs(runs, name);
    });
  }) };
  bool const edge_first{ [p] {  // p waits for it, and its pairs, before the import
    std::lock_guard const deps_lock(p->deps_mutex);
    return std::ranges::any_of(p->dependencies, [](auto const &dep) {
      return dep.second.needed_by == pkg_phase::pkg_import;
    });
  }() };
  auto const [runs_text, runs_code]{ [&] {
    auto const lua_acc{ p->lua.lock() };
    sol::state_view lua{ *lua_acc };
    if (hit && lua["EXPORTABLE"] == true) {  // the archive is the payload: no verb runs
      return std::pair{ false, edge_first && pair_below };
    }
    auto const any{ [&](sol::type type) {
      return std::ranges::any_of(kPayloadVerbs, [&](auto const &verb) {
        return lua[verb.first].get_type() == type;
      });
    } };
    return std::pair{ any(sol::type::string),
                      any(sol::type::function) || pair_below ||
                          lua["FETCH"].get_type() == sol::type::function };
  }() };
  if (runs_text) {
    eng.default_shell(p);
  } else if (runs_code) {
    eng.settle_default_shell(p);
  }
}

// Compute hash and perform cache lookup. The Lua state is locked only to read
// PLATFORM/ARCH and released before ensure_pkg: ensure_pkg acquires the cache
// entry's file lock, and holding p->lua across that would invert the lock order
// taken by later phases (cache lock, then p->lua).
cache::ensure_result compute_hash_and_lookup_cache(pkg *p,
                                                   engine &eng,
                                                   bool build = false) {
  hash_memo closure;
  p->canonical_identity_hash = cache_hash(*p, closure);
  std::string const hash_prefix{ p->canonical_identity_hash.substr(0, 16) };

  auto const [platform, arch]{ [&] {
    auto const lua_acc{ p->lua.lock() };
    sol::state_view lua{ *lua_acc };
    return std::pair{ lua["envy"]["PLATFORM"].get<std::string>(),
                      lua["envy"]["ARCH"].get<std::string>() };
  }() };

  cache &c{ *p->cache_ptr };
  auto const pkg_path{
    c.compute_pkg_path(p->cfg->identity, p->display, platform, arch, hash_prefix)
  };
  if (!c.read_only() && !cache::is_entry_complete(pkg_path.parent_path())) {
    await_other_builds(p, eng, closure, platform, arch, hash_prefix, build);
  }

  return c.ensure_pkg(p->cfg->identity,
                      p->display,
                      platform,
                      arch,
                      hash_prefix,
                      pkg_lock_wait(p, {}, p->tui_section, p->cfg->identity));
}

// p's dependencies' hashes, a bundle's own dependencies in its place: it carries specs and
// is none of their inputs, so a bundle bump alone moves no entry.
void dep_hashes(pkg const &p, hash_memo &memo, std::vector<std::string> &out) {
  std::vector<pkg const *> const deps{ [&] {  // snapshot: never nest two deps_mutexes
    std::vector<pkg const *> v;
    std::lock_guard const deps_lock(p.deps_mutex);
    for (auto const &[_, dep] : p.dependencies) { v.push_back(dep.p); }
    return v;
  }() };
  for (pkg const *d : deps) {
    if (d->cfg->is_bundle()) {
      dep_hashes(*d, memo, out);
    } else {
      out.push_back(cache_hash(*d, memo));
    }
  }
}

// BLAKE3("identity{opts}|dep_hash|...|shell ..."), dependency hashes sorted: whatever any
// edge resolved to, however deep, reaches every dependent.
std::string cache_hash(pkg const &p, hash_memo &memo) {
  if (auto const it{ std::ranges::find(memo, &p, &hash_memo::value_type::first) };
      it != memo.end()) {
    return it->second;
  }
  std::vector<std::string> const hashes{ [&] {
    std::vector<std::string> out;
    dep_hashes(p, memo, out);
    util_sort(out);
    return out;
  }() };
  std::string const key{ [&] {
    std::string k{ p.cfg->format_key() };
    for (auto const &h : hashes) { (k += '|') += h; }
    if (auto const *const shell{ p.eng ? p.eng->hashed_shell(p) : nullptr }) {
      (k += "|shell ") += shell->key;
      for (pkg const *d : p.eng->project_shell_deps()) {
        (k += '|') += cache_hash(*d, memo);
      }
    }
    return k;
  }() };
  auto const digest{ blake3_hash(key.data(), key.size()) };
  return memo.emplace_back(&p, util_bytes_to_hex(digest.data(), 32)).second;
}

}  // namespace

std::string pkg_cache_hash(pkg const &p) {
  hash_memo memo;
  return cache_hash(p, memo);
}

namespace {

// Checks string verbs' {{ }} before fetch; check waits on every dependency's, so all load.
void check_verb_products(pkg *p) {
  auto const shell{ pkg_known_shell(p) };  // nullopt: shell rules checked at run time
  auto const lua_acc{ p->lua.lock() };
  sol::state_view lua{ *lua_acc };
  for (auto const &[verb, phase] : kPayloadVerbs) {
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

void check_again_to_build(pkg *p, engine &eng) {
  if (eng.default_shell_known(p)) { return; }  // no wait for it builds anything
  auto const date{ p->lock->source_date() };
  p->lock.reset();  // an imported fetch/ stays
  auto again{ compute_hash_and_lookup_cache(p, eng, true) };
  if (again.lock) {
    p->lock = std::move(again.lock);
    p->lock->source_date() = date;
  } else {
    p->pkg_path = again.pkg_path;
    p->was_cache_hit = true;
    tui::debug("check: another envy finished %s", again.pkg_path.string().c_str());
  }
}

void run_check_phase(pkg *p, engine &eng) {
  phase_trace_scope const phase_scope{ p->cfg->identity,
                                       pkg_phase::pkg_check,
                                       std::chrono::steady_clock::now() };

  // User-managed packages do all their work in check-gated SETUP pairs; the
  // shared cache holds nothing for them, so there is nothing to look up.
  if (p->type != pkg_type::CACHE_MANAGED) { return; }

  auto cache_result{ compute_hash_and_lookup_cache(p, eng) };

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
