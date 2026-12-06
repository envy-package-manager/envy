#include "pkg_env.h"

#include "cache.h"
#include "engine.h"
#include "lua_ctx/lua_phase_context.h"
#include "lua_error_formatter.h"
#include "manifest.h"
#include "phases/phase_check.h"
#include "pkg.h"
#include "pkg_state.h"
#include "platform.h"
#include "product_expand.h"
#include "sol_util.h"
#include "tui.h"
#include "util.h"

#include "picojson.h"
#include "sol/sol.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace envy {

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

shell_env_t pkg_env_for_phase(pkg *p, pkg_phase phase, std::filesystem::path const &root) {
  shell_env_t env{ env_pristine() };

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

  // Product scripts land behind every ENV edit below: a provider's own PATH wins. Not for
  // bootstrap members: they build mid-resolution, which a script's resolve would await.
  bool const bootstrap{ std::ranges::any_of(
      kAllClosures, [&](pkg_closure k) { return p->in_closure(k); }) };
  std::filesystem::path const bin{ bootstrap ? std::filesystem::path{}
                                             : product_bin_dir(p, true) };
  if (!bin.empty()) {
    env_ops_apply(env,
                  { { .name = "PATH",
                      .op = env_edit{ .prepend = { util_path_to_utf8(bin) },
                                      .sep = std::string(1, env_path_sep()) } } });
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

  if (!bin.empty()) {  // what the scripts' `product --run` rebuilds this phase from
    picojson::object at;
    at["bin"] = picojson::value{ util_path_to_utf8(bin) };
    at["manifest"] =
        picojson::value{ util_path_to_utf8(p->eng->get_manifest()->manifest_path) };
    at["pkg"] = picojson::value{ p->key.canonical() };
    at["phase"] = picojson::value{ std::string{ pkg_phase_name(phase) } };
    at["root"] = picojson::value{ util_path_to_utf8(root) };
    env_put(env, kEnvPhase, picojson::value{ std::move(at) }.serialize());
    env_put(env, "ENVY_CACHE_ROOT", util_path_to_utf8(p->eng->cache_root()));  // its envy
  }
  return env;
}

shell_env_t pkg_env_for_context(phase_context const *ctx) {
  auto const root{ pkg_env_root(ctx) };
  return root ? pkg_env_for_phase(ctx->p, ctx->p->current_phase.load(), *root)
              : env_pristine();
}

}  // namespace envy
