#include "pkg_env.h"

#include "cache.h"
#include "deploy.h"
#include "engine.h"
#include "lua_ctx/lua_phase_context.h"
#include "lua_error_formatter.h"
#include "manifest.h"
#include "phases/phase_check.h"
#include "pkg.h"
#include "pkg_state.h"
#include "platform.h"
#include "product_expand.h"
#include "run_chain.h"
#include "sol_util.h"
#include "termination.h"
#include "tui.h"
#include "tui_actions.h"
#include "util.h"

#include "picojson.h"
#include "sol/sol.hpp"

#include <chrono>
#include <initializer_list>
#include <mutex>
#include <numeric>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace envy {

namespace {

constexpr char kWorkShell[]{ "DEFAULT_SHELL" };  // no package's: identities hold a '.'

// What a mark is one of: the same package in another cache is other work.
std::string runs_above_key(manifest const &m, std::filesystem::path const &cache_root) {
  return run_chain_key(cache_root) + '\n' + run_chain_key(m.manifest_path);
}

bool runs_above(engine const *eng,
                std::string const &mark,
                decltype(run_chain_running) &is = run_chain_running) {
  // As inherited: env_pristine throws on another envy's activation, which this outlives.
  static std::string const above{ [] {
    auto const live{ shell_getenv() };
    auto const *const v{ env_get(live, kEnvRunsAbove) };
    return v ? *v : std::string{};
  }() };
  manifest const *const m{ eng ? eng->get_manifest() : nullptr };
  return m && !above.empty() && is(above, runs_above_key(*m, eng->cache_root()), mark);
}

// Children learn that `marks` run above them, and wait for them.
void mark_running(shell_env_t &env,
                  engine const &eng,
                  std::initializer_list<std::string> marks) {
  std::string const key{ runs_above_key(*eng.get_manifest(), eng.cache_root()) };
  std::string const above{ [&] {
    auto const *const v{ env_get(env, kEnvRunsAbove) };
    return !v ? std::string{} : termination_in_background() ? run_chain_with_left(*v) : *v;
  }() };
  env_put(
      env,
      kEnvRunsAbove,
      std::accumulate(marks.begin(), marks.end(), above, [&](auto const &raw, auto &m) {
        return m.empty() ? raw : run_chain_with_running(raw, key, m);
      }));
}

}  // namespace

std::string pkg_work_pair(std::string_view pair) {
  return " SETUP." + std::string{ pair };
}

bool pkg_runs_above(pkg const *p, std::string_view work) {
  return runs_above(p->eng, p->key.canonical() + std::string{ work });
}

std::optional<default_shell_decl> pkg_shell_from_above(manifest const &m) {
  auto const live{ shell_getenv() };
  auto const *const v{ env_get(live, kEnvRunShell) };
  return v ? run_chain_shell(*v, run_chain_key(m.manifest_path), m.inputs_digest)
           : std::nullopt;
}

bool pkg_shell_above(engine const &eng) { return runs_above(&eng, kWorkShell); }

platform::file_lock::contended_cb_t pkg_lock_wait(pkg const *p,
                                                  std::string_view work,
                                                  tui::section_handle section,
                                                  std::string what) {
  if (!pkg_runs_above(p, work)) {
    return tui_actions::lock_wait_spinner(section, p->cfg->identity, std::move(what));
  }

  auto show{ tui_actions::lock_wait_spinner(section,
                                            p->cfg->identity,
                                            what + ", which started this call") };
  if (termination_in_background() ||
      runs_above(p->eng, p->key.canonical() + std::string{ work }, run_chain_left)) {
    return show;
  }

  using clock = std::chrono::steady_clock;
  return [show = std::move(show),
          what = std::move(what),
          since = std::optional<clock::time_point>{}]() mutable {
    if (!since) {
      since = clock::now();
      if (show) { show(); }
    }
    if (clock::now() - *since < std::chrono::seconds{ 10 }) { return true; }
    throw_runtime_error({ what,
                          " started this call and is waiting for it, so neither can end: "
                          "its scripts cannot use what they are still setting up" });
  };
}

std::filesystem::path pkg_predicted_path(pkg *p) {
  return p->cache_ptr->compute_pkg_path(p->cfg->identity,
                                        p->display,
                                        platform::os_name(),
                                        platform::arch_name(),
                                        pkg_cache_hash(*p).substr(0, 16));
}

std::optional<std::filesystem::path> pkg_env_root(phase_context const *ctx) {
  if (!ctx || !ctx->p) { return std::nullopt; }
  if (ctx->env_root) { return *ctx->env_root; }
  return ctx->lock ? std::optional{ ctx->lock->tmp_dir() } : std::nullopt;
}

sol::object pkg_env_call(pkg *p,
                         sol::state_view lua,
                         sol::object const &fn,
                         std::string_view what,
                         std::optional<std::filesystem::path> const &pkg_path,
                         std::filesystem::path const &root) {
  sol::object const dir{ pkg_path
                             ? sol::make_object(lua, util_path_with_separator(*pkg_path))
                             : sol::make_object(lua, sol::lua_nil) };
  sol::object const opts{ // a copy: validation calls a command fn before its phases
                          sol_util_deserialize_options(lua, p->cfg->serialized_options)
  };
  sol::object result{ call_lua_function_with_enriched_errors(p, what, [&] {
    return fn.as<sol::protected_function>()(
        dir,
        util_path_with_separator(pkg_state_dir(p, root)),
        opts);
  }) };
  return result;
}

std::optional<env_ops> pkg_env_eval(pkg *p,
                                    std::optional<std::filesystem::path> const &pkg_path,
                                    std::filesystem::path const &root) {
  if (!p->has_env) { return std::nullopt; }

  auto const lua_acc{ p->lua.lock() };
  if (!lua_acc) { return std::nullopt; }
  sol::state_view lua{ *lua_acc };
  sol::object const env_obj{ lua["ENV"] };
  std::string const context{ "spec '" + p->cfg->identity + "'" };
  if (env_obj.get_type() != sol::type::function) {
    return env_ops_parse(env_obj, context);
  }

  sol::object const result{ pkg_env_call(p, lua, env_obj, "ENV", pkg_path, root) };

  if (!result.valid() || result.get_type() == sol::type::lua_nil) { return env_ops{}; }
  return env_ops_parse(result, context);
}

shell_env_t pkg_env_for_phase(pkg *p,
                              pkg_phase phase,
                              std::filesystem::path const &root,
                              std::string_view work) {
  shell_env_t env{ env_for_children() };

  // Breadth-first from the edges this phase waits on, each package at its nearest depth.
  // Every gated dependency is satisfied, so its whole closure has finished too.
  std::unordered_map<pkg *, int> depth;
  std::vector<pkg *> frontier{ [&] {
    std::vector<pkg *> out;
    std::lock_guard const deps_lock(p->deps_mutex);
    for (auto const &[_, dep] : p->dependencies) {
      if (dep.needed_by <= phase) { out.push_back(dep.p); }
    }
    return out;
  }() };
  for (int d{ 1 }; !frontier.empty(); ++d) {
    std::vector<pkg *> next;
    for (pkg *q : frontier) {
      if (!depth.emplace(q, d).second) { continue; }
      std::lock_guard const deps_lock(q->deps_mutex);
      for (auto const &[_, dep] : q->dependencies) { next.push_back(dep.p); }
    }
    frontier = std::move(next);
  }

  // Behind every ENV edit below, so a provider's own PATH wins. Payload phases only: spec
  // fetches and bootstrap members build mid-resolution; SETUP pairs probe the host.
  bool const payload{ phase >= pkg_phase::pkg_fetch && phase <= pkg_phase::pkg_install };
  manifest const *const m{ p->eng ? p->eng->get_manifest() : nullptr };
  std::filesystem::path const bin{ [&]() -> std::filesystem::path {
    if (!payload || p->in_any_closure() || !m || !deploy_active(m->meta)) { return {}; }
    auto dir{ product_bin_dir(p) };
    return deploy_launcher_finds_manifest(dir) ? dir : std::filesystem::path{};
  }() };
  if (!bin.empty()) {
    env_ops_apply(env,
                  { { .name = "PATH",
                      .op = env_edit{ .prepend = { util_path_to_utf8(bin) },
                                      .sep = std::string(1, env_path_sep()) } } });
    picojson::array roots;
    for (auto &r : p->eng->resolved_roots()) { roots.emplace_back(std::move(r)); }
    picojson::object at;
    at["bin"] = picojson::value{ util_path_to_utf8(bin) };
    at["manifest"] = picojson::value{ util_path_to_utf8(m->manifest_path) };
    at["pkg"] = picojson::value{ p->key.canonical() };
    at["phase"] = picojson::value{ std::string{ pkg_phase_name(phase) } };
    at["root"] = picojson::value{ util_path_to_utf8(root) };
    at["roots"] = picojson::value{ std::move(roots) };
    at["hash"] = picojson::value{ pkg_cache_hash(*p) };
    env_put(env, kEnvPhase, picojson::value{ std::move(at) }.serialize());
    if (p->cache_ptr->root_overridden()) {  // the scripts' launcher finds this run's envy
      env_put(env, "ENVY_CACHE_ROOT", util_path_to_utf8(p->cache_ptr->root()));
    }
  }
  if (m && phase >= pkg_phase::pkg_fetch) {
    if (auto const shell{ p->eng->shell_for_children(p) }; shell && shell->value) {
      std::string const *const above{ env_get(env, kEnvRunShell) };
      env_put(env,
              kEnvRunShell,
              run_chain_with_shell(above ? *above : std::string{},
                                   run_chain_key(m->manifest_path),
                                   m->inputs_digest,
                                   *shell));
    }
  }
  if (m) {
    bool const again{ work == kWorkCheck && pkg_runs_above(p, kWorkCheck) };
    mark_running(env,
                 *p->eng,
                 { p->key.canonical() + std::string{ again ? kWorkCheckAgain : work },
                   p->in_closure(pkg_closure::default_shell) ? kWorkShell : "" });
  }

  std::vector<std::pair<int, pkg *>> order;
  for (auto const &[q, d] : depth) {
    if (q->has_env) { order.emplace_back(d, q); }
  }
  util_sort(order, [](auto const &a, auto const &b) {
    return a.first != b.first ? a.first > b.first
                              : a.second->key.canonical() < b.second->key.canonical();
  });

  for (auto const &[d, q] : order) {
    std::optional<std::filesystem::path> const pkg_path{
      q->type == pkg_type::CACHE_MANAGED && !q->pkg_path.empty()
          ? std::optional{ q->pkg_path }
          : std::nullopt
    };
    if (auto const ops{ pkg_env_eval(q, pkg_path, root) }) {
      tui::debug("env: %s (depth %d)", q->cfg->identity.c_str(), d);
      env_ops_apply(env, *ops);
    }
  }

  return env;
}

shell_env_t pkg_env_for_context(phase_context const *ctx) {
  if (auto const root{ pkg_env_root(ctx) }) {
    return pkg_env_for_phase(ctx->p, ctx->p->current_phase.load(), *root, ctx->work);
  }
  auto env{ env_for_children() };
  if (ctx && ctx->p && ctx->p->in_closure(pkg_closure::default_shell)) {
    mark_running(env, *ctx->eng, { kWorkShell });  // DEFAULT_SHELL's function itself
  }
  return env;
}

}  // namespace envy
