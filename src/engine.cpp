#include "engine.h"

#include "deploy.h"
#include "envy_release.h"
#include "fetch.h"
#include "lua_ctx/lua_phase_context.h"
#include "lua_error_formatter.h"
#include "manifest.h"
#include "package_depot.h"
#include "phases/phase_build.h"
#include "phases/phase_check.h"
#include "phases/phase_completion.h"
#include "phases/phase_export.h"
#include "phases/phase_fetch.h"
#include "phases/phase_import.h"
#include "phases/phase_install.h"
#include "phases/phase_setup.h"
#include "phases/phase_spec_fetch.h"
#include "phases/phase_stage.h"
#include "phases/phase_vendor.h"
#include "pkg.h"
#include "pkg_env.h"
#include "pkg_key.h"
#include "pkg_phase.h"
#include "platform.h"
#include "product_util.h"
#include "tui.h"
#include "tui_actions.h"
#include "uri.h"
#include "util.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <exception>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

namespace envy {

namespace {

// Watermark after which a dependency's artifacts and host-side SETUP state are
// available: setup completed (= export may begin). Dependencies are waited on
// to this point (not completion) so that export can overlap with dependents'
// builds — the edge ratchets the dependency through export without waiting for
// it. Setup must complete before dependents proceed: user-managed packages do
// all their work in SETUP pairs.
constexpr int kDependencySatisfiedWatermark{ static_cast<int>(pkg_phase::pkg_setup) + 1 };
constexpr int kDependencyRunThroughWatermark{ static_cast<int>(pkg_phase::pkg_export) +
                                              1 };
// A package's hash folds in its dependencies' (pkg_cache_hash), so check waits for every
// dependency's check, needed or not: by induction its whole closure has loaded.
constexpr int kDependencyHashedWatermark{ static_cast<int>(pkg_phase::pkg_check) + 1 };
static_assert(kDependencySatisfiedWatermark == static_cast<int>(pkg_phase::pkg_export) &&
                  kDependencySatisfiedWatermark < static_cast<int>(pkg_phase::completion),
              "pkg_setup must be followed by pkg_export before completion");

using phase_func_t = void (*)(pkg *, engine &);

constexpr std::array<phase_func_t, pkg_phase_count> phase_dispatch_table{
  run_spec_fetch_phase,  // pkg_phase::spec_fetch
  run_check_phase,       // pkg_phase::pkg_check
  run_import_phase,      // pkg_phase::pkg_import
  run_fetch_phase,       // pkg_phase::pkg_fetch
  run_stage_phase,       // pkg_phase::pkg_stage
  run_build_phase,       // pkg_phase::pkg_build
  run_install_phase,     // pkg_phase::pkg_install
  run_setup_phase,       // pkg_phase::pkg_setup
  run_export_phase,      // pkg_phase::pkg_export
  run_vendor_phase,      // pkg_phase::pkg_vendor
  run_completion_phase,  // pkg_phase::completion
};

// Trace mapping: watermark w = "first w steps completed"; the corresponding
// "current" phase in legacy trace terms is the last completed step, w - 1.
constexpr pkg_phase phase_from_watermark(int w) { return static_cast<pkg_phase>(w - 1); }

constexpr std::string_view kSetupPairInfix{ "#setup:" };

// Where a SETUP pair's key leaves its package's; npos for any other task's. A package's
// options may spell the infix too, but they end in '}', which no pair's name holds.
constexpr size_t setup_pair_at(std::string_view key) {
  return key.ends_with('}') ? std::string_view::npos : key.rfind(kSetupPairInfix);
}

constexpr bool is_setup_pair_key(std::string_view key) {
  return setup_pair_at(key) != std::string_view::npos;
}

// Engine-owned task keys ("#depot", "#default_shell"): not packages, and pkg_key
// throws on them. A SETUP pair key is "<canonical>#setup:<name>", so it never leads.
constexpr bool is_engine_task_key(std::string_view key) { return key.starts_with('#'); }

// The synthetic package a manifest-wide DEFAULT_SHELL function authorizes against.
constexpr char kDefaultShellConsumerIdentity[]{ "envy.DEFAULT_SHELL@v1" };

// The verb `p` last ran, as specs spell it; on_start's work is the spec fetch's.
std::string last_verb(pkg const *p) {
  pkg_phase const phase{ p->current_phase };
  std::string verb{ pkg_phase_name(phase == pkg_phase::none ? pkg_phase::spec_fetch
                                                            : phase) };
  for (char &c : verb) { c = static_cast<char>(std::toupper(c)); }
  return verb;
}

// Machine-stable kind for the trace: which built-in, or which custom form.
constexpr std::string_view shell_kind_name(resolved_shell const &shell) {
  return envy::visit(
      match{ [](shell_choice c) -> std::string_view {
              switch (c) {
                case shell_choice::bash: return "bash";
                case shell_choice::sh: return "sh";
                case shell_choice::cmd: return "cmd";
                case shell_choice::powershell: return "powershell";
              }
              return "unknown";
            },
             [](custom_shell_file const &) -> std::string_view { return "file"; },
             [](custom_shell_inline const &) -> std::string_view { return "inline"; } },
      shell);
}

// Why `member` is in `kind`: the recorded reason, else the closure's name.
std::string closure_reason(pkg const &member, pkg_closure kind) {
  auto const &reason{ member.closure_reasons[pkg_closure_index(kind)] };
  return reason.empty() ? "in the " + std::string{ pkg_closure_name(kind) } : reason;
}

// Refuses spec-selected pairs (pair -> spec) on a closure member. Merge and mark build it
// from the same inputs, so both orders report the same text.
std::string late_setup_selection_error(
    pkg const &member,
    pkg_closure kind,
    std::map<std::string, std::string> const &selections) {
  std::map<std::string, std::vector<std::string>> by_spec;
  for (auto const &[pair, spec] : selections) { by_spec[spec].push_back(pair); }

  auto const &identity{ member.cfg->identity };
  std::ostringstream oss;
  oss << "'" << identity << "' cannot take a SETUP selection from ";
  char const *spec_sep{ "" };
  for (auto const &[spec, pairs] : by_spec) {
    oss << spec_sep << "spec '" << spec << "' (pair" << (pairs.size() > 1 ? "s" : "");
    char const *pair_sep{ " " };
    for (auto const &pair : pairs) {
      oss << pair_sep << "'" << pair << "'";
      pair_sep = ", ";
    }
    oss << ")";
    spec_sep = " or ";
  }
  oss << ": it is " << closure_reason(member, kind)
      << ", so its setup phase can run before every spec's DEPENDENCIES have been read. "
      << "Select " << (selections.size() > 1 ? "the pairs" : "the pair")
      << " in a manifest PACKAGES entry for '" << identity << "' instead";
  return oss.str();
}

// The edge path from → … → to, or empty when `to` is unreachable. Each node's lock
// is held only long enough to snapshot its edges, so no two pkg locks ever nest.
std::vector<pkg *> dependency_path(pkg *from, pkg *to) {
  if (from == to) { return { from }; }

  std::unordered_map<pkg *, pkg *> came_from{ { from, nullptr } };
  std::vector<pkg *> stack{ from };

  while (!stack.empty()) {
    pkg *const current{ stack.back() };
    stack.pop_back();

    auto const children{ [current] {
      std::lock_guard const deps_lock(current->deps_mutex);
      std::vector<pkg *> c;
      c.reserve(current->dependencies.size());
      for (auto const &[_, dep_info] : current->dependencies) { c.push_back(dep_info.p); }
      return c;
    }() };

    for (pkg *child : children) {
      if (!came_from.emplace(child, current).second) { continue; }
      if (child != to) {
        stack.push_back(child);
        continue;
      }
      std::vector<pkg *> path{ child };
      for (pkg *at{ current }; at; at = came_from.at(at)) { path.push_back(at); }
      std::ranges::reverse(path);
      return path;
    }
  }

  return {};
}

// Two cfgs on one pkg_key: the key is identity plus options, never the source, so the cfg
// that won the insert would silently decide what gets fetched. Refuse a provable
// disagreement; warn when two Lua closures make the pair incomparable.
void validate_source_redeclaration(pkg_cfg const *winner, pkg_cfg const *other) {
  auto const where{ [](pkg_cfg const *cfg) {
    return cfg->declaring_file_path.empty() ? std::string{ "<unknown>" }
                                            : cfg->declaring_file_path.string();
  } };

  auto const *a{ std::get_if<pkg_cfg::bundle_source>(&winner->source) };
  auto const *b{ std::get_if<pkg_cfg::bundle_source>(&other->source) };
  bool const bundles{ a && b };
  std::string const what{ bundles ? "bundle" : "spec" };
  std::string const subject{ bundles ? a->bundle_identity : winner->identity };

  switch (pkg_cfg_source_compare(winner->source, other->source)) {
    case pkg_source_match::SAME: return;

    case pkg_source_match::INCOMPARABLE:
      // Custom fetch closures: both were written to produce this payload, so run the
      // winner rather than failing, but say which declaration lost.
      tui::warn(
          "%s '%s' declares a custom fetch function in both %s and %s; the one in %s "
          "will run",
          what.c_str(),
          subject.c_str(),
          where(winner).c_str(),
          where(other).c_str(),
          where(winner).c_str());
      return;

    case pkg_source_match::DIFFERENT:
      if (bundles && a->bundle_identity != b->bundle_identity) {
        throw_runtime_error({ "spec '",
                              winner->identity,
                              "' is requested from two different bundles: '",
                              a->bundle_identity,
                              "' (",
                              where(winner),
                              ") and '",
                              b->bundle_identity,
                              "' (",
                              where(other),
                              "); one declaration must be corrected" });
      }
      throw_runtime_error({ what,
                            " '",
                            subject,
                            "' is declared with conflicting sources in ",
                            where(winner),
                            " and ",
                            where(other),
                            "; a ",
                            what,
                            " identity must name one payload" });
  }
}

// Union `names` into dep's selection; `selector` is the asking spec, null: the manifest.
// A spec's pair on a closure member is refused here and in mark_closure, under dep's lock.
void merge_setup_selection(pkg *dep,
                           std::vector<std::string> const &names,
                           pkg_cfg const *selector) {
  if (names.empty()) { return; }

  std::lock_guard const deps_lock(dep->deps_mutex);
  if (selector) {
    std::map<std::string, std::string> late;  // pairs the manifest didn't already select
    for (auto const &name : names) {
      if (!dep->setup_selected.contains(name) ||
          dep->spec_setup_selections.contains(name)) {
        late.try_emplace(name, selector->identity);
      }
    }
    for (auto const kind : kAllClosures) {
      if (!late.empty() && dep->in_closure(kind)) {
        throw_runtime_error({ late_setup_selection_error(*dep, kind, late) });
      }
    }
    dep->spec_setup_selections.insert(late.begin(), late.end());
  } else {
    for (auto const &name : names) { dep->spec_setup_selections.erase(name); }  // ours now
  }

  size_t const before{ dep->setup_selected.size() };
  dep->setup_selected.insert(names.begin(), names.end());
  if (dep->setup_selection_consumed && dep->setup_selected.size() != before) {
    throw_runtime_error({ "SETUP selection for ",
                          dep->cfg->identity,
                          " arrived after its setup phase ran; select pairs from "
                          "entries that resolve before the package executes" });
  }
}

// Record `provider` as the answer to `wr`, under `p`'s lock. The hash needs nothing
// here: the edge wire_dependency adds carries the provider's hash into p's.
void record_resolution(pkg *p, pkg::weak_reference *wr, pkg *provider) {
  std::lock_guard const deps_lock(p->deps_mutex);
  wr->resolved = provider;

  if (!wr->is_product) { return; }
  auto const it{ p->product_dependencies.find(wr->query) };
  if (it == p->product_dependencies.end()) { return; }
  it->second.provider = provider;
  if (!wr->constraint_identity.empty()) {
    it->second.constraint_identity = wr->constraint_identity;
  }
}

// Log + trace a resolved product dependency. No-op for non-product references.
// `via` is one of "registry" | "fallback".
void trace_product_resolution(pkg const *consumer,
                              pkg::weak_reference const *wr,
                              pkg const *provider,
                              char const *via) {
  if (!wr->is_product) { return; }
  bool const fallback{ std::string_view{ via } == "fallback" };
  tui::debug("resolve: [%s] product '%s' → %s%s",
             consumer->cfg->identity.c_str(),
             wr->query.c_str(),
             provider->cfg->identity.c_str(),
             fallback ? " (fallback)" : "");
  ENVY_TRACE(product_resolved,
             consumer->cfg->identity,
             .product = wr->query,
             .provider = provider->cfg->identity,
             .via = via);
}

}  // namespace

void engine::wire_dependency(pkg *parent,
                             pkg *dep,
                             pkg_phase needed_by,
                             std::string_view kind) {
  {
    // mutex_ spans check and insert (order mutex_ → deps_mutex, never reversed):
    // two workers must not both find no cycle and then both add their edge.
    std::lock_guard const lock(mutex_);

    // Reachability, not the spawn path: an edge closes a cycle exactly when its
    // target already reaches the parent, however it got there.
    if (auto const path{ dependency_path(dep, parent) }; !path.empty()) {
      std::string msg{ std::string{ kind } + " cycle detected: " + parent->cfg->identity };
      for (pkg const *node : path) { msg += " -> " + node->cfg->identity; }
      throw_runtime_error({ msg });
    }

    std::lock_guard const deps_lock(parent->deps_mutex);
    auto const [it, inserted]{ parent->dependencies.try_emplace(
        dep->cfg->identity,
        pkg::dependency_info{ .p = dep, .needed_by = needed_by }) };

    // Neither this map nor the Lua API that reads it can express two option
    // variants of one identity, so the second one is an error rather than a
    // silent overwrite.
    if (!inserted && it->second.p != dep) {
      throw_runtime_error({ "spec '",
                            parent->cfg->identity,
                            "' depends on '",
                            dep->cfg->identity,
                            "' twice with different options: '",
                            it->second.p->key.canonical(),
                            "' and '",
                            dep->key.canonical(),
                            "'" });
    }

    bool const tightened{ !inserted && needed_by < it->second.needed_by };
    if (tightened) { it->second.needed_by = needed_by; }
    if (inserted || tightened) {
      ENVY_TRACE(dependency_added,
                 parent->cfg->identity,
                 .dependency = dep->cfg->identity,
                 .needed_by = it->second.needed_by);
    }
  }

  propagate_closures(parent, dep);
}

engine::engine(cache &cache, manifest const *manifest, platform_target target)
    : cache_(cache),
      manifest_(manifest),
      target_(target),
      default_shell_decl_(manifest ? manifest->get_default_shell() : default_shell_decl{}),
      core_(make_trace_observer()) {
  if (!manifest) { return; }
  adopted_shell_ = pkg_shell_from_above(*manifest);
  if (adopted_shell_ && !default_shell_decl_.is_function) {
    default_shell_decl_.value = adopted_shell_->value;
  }
  for (pkg_cfg const *cfg : manifest->packages) {
    if (cfg->setup && util_platform_matches(cfg->platforms, platform::host())) {
      manifest_setups_.emplace_back(*cfg, cfg);
    }
  }
}

engine::~engine() = default;  // core_ (declared last) fails + joins workers first

std::string engine::trace_display(std::string const &key) const {
  if (is_setup_pair_key(key) || is_engine_task_key(key)) { return key; }
  std::lock_guard const lock(mutex_);
  auto const it{ packages_.find(pkg_key{ key }) };
  return it != packages_.end() ? it->second->cfg->identity : key;
}

task_engine::observer engine::make_trace_observer() {
  task_engine::observer obs;

  obs.blocked =
      [this](std::string const &key, int step, std::string const &dep, int watermark) {
        if (!tui::g_trace_enabled) { return; }
        bool const pair{ is_setup_pair_key(key) };
        ENVY_TRACE(
            phase_blocked,
            trace_display(key),
            .blocked_at_phase = pair ? pkg_phase::pkg_setup : static_cast<pkg_phase>(step),
            .waiting_for = trace_display(dep),
            .target_phase =
                pair ? pkg_phase::completion : phase_from_watermark(watermark));
      };
  obs.unblocked = [this](std::string const &key, int step, std::string const &dep) {
    if (!tui::g_trace_enabled) { return; }
    ENVY_TRACE(phase_unblocked,
               trace_display(key),
               .unblocked_at_phase = is_setup_pair_key(key) ? pkg_phase::pkg_setup
                                                            : static_cast<pkg_phase>(step),
               .dependency = trace_display(dep));
  };
  obs.target_extended = [this](std::string const &key, int old_done, int new_target) {
    if (!tui::g_trace_enabled) { return; }
    ENVY_TRACE(target_extended,
               trace_display(key),
               .old_target = phase_from_watermark(old_done),
               .new_target = phase_from_watermark(new_target));
  };

  return obs;
}

task_engine::task_config engine::make_pkg_task_config(pkg *p) {
  task_engine::task_config cfg;
  cfg.key = p->key.canonical();
  cfg.step_count = pkg_phase_count;

  cfg.on_start = [this, p] {
    // Fetch/source dependencies must be wired before step 0's edge query so
    // spec loading blocks on the bundles it needs.
    if (!p->cfg->source_dependencies.empty()) { process_fetch_dependencies(p); }
  };

  cfg.edges = [p](int step) {
    // Snapshot under deps_mutex — the resolution loop may wire weak deps into
    // this map concurrently. Re-waiting satisfied edges on later steps is cheap.
    std::vector<task_engine::edge> edges;
    std::lock_guard const deps_lock(p->deps_mutex);
    for (auto const &[dep_identity, dep_info] : p->dependencies) {
      if (step >= static_cast<int>(dep_info.needed_by)) {
        edges.push_back({ dep_info.p->key.canonical(),
                          kDependencySatisfiedWatermark,
                          kDependencyRunThroughWatermark });
      } else if (step >= static_cast<int>(pkg_phase::pkg_check)) {
        edges.push_back({ dep_info.p->key.canonical(),
                          kDependencyHashedWatermark,
                          kDependencyHashedWatermark });
      }
    }
    return edges;
  };

  cfg.step = [this, p](int step) {
    // Ambient log context for this whole step: every debug/info/warn/error line
    // (including those emitted from cache/extract called by phase code) is
    // auto-prefixed "[identity]". Deleted hand-rolled [%s] prefixes rely on this.
    tui::log_ctx_scope const log_ctx{ p->cfg->identity };
    p->current_phase.store(static_cast<pkg_phase>(step));

    if (static_cast<pkg_phase>(step) == pkg_phase::spec_fetch) {
      p->build_start = std::chrono::steady_clock::now();
    }

    phase_dispatch_table[step](p, *this);

    if (static_cast<pkg_phase>(step) == pkg_phase::spec_fetch) {
      // Publish before the completion flag: a consumer's edge waits on
      // pkg_export, which is strictly later, so the entry is always visible by
      // the time anyone can legally read this package's products.
      register_products(p);
      p->spec_fetch_completed = true;
      on_spec_fetch_complete();

      // BUNDLE_ONLY packages stop after spec_fetch — no lua state to execute — but
      // they still report through the completion phase, so a bundle gets the same
      // outcome row, trace event, and off-TTY line as any other package.
      if (p->type == pkg_type::BUNDLE_ONLY) {
        run_completion_phase(p, *this);
        return true;
      }
    }
    return false;
  };

  cfg.describe_error = [p](std::string const &error) {
    return format_pkg_error(*p->cfg, last_verb(p), error);
  };

  cfg.on_failed = [this, p] {
    if (p->lock) { p->lock.reset(); }  // on the acquiring thread, not at teardown
    report_failed_pkg(p);
    if (!p->spec_fetch_completed) { on_spec_fetch_complete(); }
  };

  return cfg;
}

void engine::log_failure(std::string const &key) {
  auto const f{ core_.failure_of(key) };
  if (resolving_ || f.error.empty() || !f.origin.empty()) { return; }
  {
    std::lock_guard const lock(mutex_);
    if (!logged_failures_.insert(f.error).second) { return; }
  }
  tui::error("%s", f.error.c_str());
}

void engine::report_failed_pkg(pkg *p) {
  auto const f{ core_.failure_of(p->key.canonical()) };
  if (resolving_ || f.error.empty()) { return; }

  std::string const pair_prefix{ f.key + std::string{ kSetupPairInfix } };
  bool const own_pair{ f.origin.starts_with(pair_prefix) };
  if (f.origin.empty() || own_pair) {
    tui::section_set_outcome(
        p->tui_section,
        tui::section_frame{
            .label = "[" + p->cfg->identity + "]",
            .content = tui::static_text_data{
                .text =
                    "failed: " + (own_pair ? "SETUP." + f.origin.substr(pair_prefix.size())
                                           : last_verb(p)) } });
    log_failure(f.key);
  } else {
    tui::log_ctx_scope const log_ctx{ p->cfg->identity };
    tui_actions::report_outcome(p->tui_section,
                                p->cfg->identity,
                                "skipped: " + f.origin + " failed",
                                true,
                                p->display);
  }
}

std::unique_ptr<pkg> engine::make_pkg(pkg_cfg const *cfg,
                                      tui::section_handle section,
                                      std::string canonical_identity_hash) {
  return std::unique_ptr<pkg>(
      new pkg{ .key = pkg_key{ *cfg },
               .cfg = cfg,
               .cache_ptr = &cache_,
               .eng = this,
               .tui_section = section,
               .lua = nullptr,
               .lock = nullptr,
               .canonical_identity_hash = std::move(canonical_identity_hash),
               .pkg_path = std::filesystem::path{},
               .result_hash = {},
               .type = pkg_type::UNKNOWN,
               .owned_dependency_cfgs = {},
               .dependencies = {},
               .product_dependencies = {},
               .weak_references = {} });
}

pkg *engine::ensure_pkg(pkg_cfg const *cfg) {
  pkg_key const key(*cfg);
  pkg *result{ nullptr };
  bool inserted{ false };

  {
    std::lock_guard const lock(mutex_);

    // Look before constructing: a duplicate call would otherwise build a whole
    // package and a TUI row only to throw them away.
    auto it{ packages_.find(key) };
    if (it == packages_.end()) {
      it = packages_.emplace(key, make_pkg(cfg, tui::section_create(), key.canonical()))
               .first;
      inserted = true;
    }
    result = it->second.get();

    if (inserted) {
      ENVY_TRACE(spec_registered, cfg->identity, .key = key.canonical());
      for (auto const &[selected, entry] : manifest_setups_) {
        if (selected == key) { merge_setup_selection(result, *entry->setup, nullptr); }
      }
    }

    // A second cfg for an existing key: the source is not part of the key, so make
    // sure the two declarations agree about what to fetch.
    if (!inserted && result->cfg != cfg) {
      validate_source_redeclaration(result->cfg, cfg);
    }

    // Merge explicit SETUP selection across referrers (union). Selection is
    // explicit-only: a referrer that omits `setup` requests nothing. Another platform's
    // entry selects nothing here, even in its own graph, whose fetch closures run.
    if (cfg->setup && util_platform_matches(cfg->platforms, platform::host())) {
      merge_setup_selection(result, *cfg->setup, cfg->parent);
    }

    // Task creation must be atomic with the packages_ insert (still under
    // mutex_; engine mutex -> core mutex ordering, never reversed): a second
    // thread that loses the try_emplace returns immediately and may start or
    // wait on the task before this thread would otherwise have created it.
    if (inserted && !core_.ensure_task(make_pkg_task_config(result))) {
      // A fresh package key must never collide with an existing task (e.g. a
      // pathological identity matching a pair-task key). Fail loudly now
      // instead of hanging later on a task with someone else's config.
      throw_runtime_error(
          { "Package task key collides with existing task: ", key.canonical() });
    }
  }

  return result;
}

pkg *engine::find_exact(pkg_key const &key) const {
  std::lock_guard const lock(mutex_);
  auto const it{ packages_.find(key) };
  return (it != packages_.end()) ? it->second.get() : nullptr;
}

pkg *engine::find_product_provider(std::string const &product_name) const {
  std::lock_guard const lock(mutex_);
  auto const it{ product_registry_.find(product_name) };
  if (it == product_registry_.end()) { return nullptr; }
  pkg *const p{ it->second.p };
  return product_util_offers(p, product_name) ? p : nullptr;
}

std::vector<product_info> engine::collect_all_products() const {
  std::vector<product_info> infos;

  {
    std::lock_guard const lock(mutex_);

    for (auto const &[key, package] : packages_) {
      // type is written during spec_fetch and pkg_path across check/import/install:
      // read each only once its own worker has published the step that writes it, or a
      // still-running closure member is a data race.
      //
      // For the type that publisher is spec_fetch_completed, not the step count. The
      // spec_fetch wrapper sets the flag, then releases the resolution barrier, and
      // only then returns -- which is when the count moves. A reader that resolve_graph
      // just let go can therefore see the count at zero and call a user-managed package
      // UNKNOWN, which `envy product --json` renders as a synthesized cache path for a
      // package that has no payload. pkg_path keeps the count: no barrier races it.
      int const done{ core_.completed(key.canonical()) };
      pkg_type const type{ package->spec_fetch_completed ? package->type
                                                         : pkg_type::UNKNOWN };
      auto const pkg_path{ done >= kDependencySatisfiedWatermark
                               ? package->pkg_path
                               : std::filesystem::path{} };

      // products/resolved_platforms are deps_mutex-guarded; mutex_ → deps_mutex
      // matches the resolution loop's order.
      std::lock_guard const deps_lock(package->deps_mutex);
      for (auto const &[prod_name, prod_entry] : package->products) {
        infos.push_back({
            .product_name = prod_name,
            .value = prod_entry.value,
            .provider_canonical = package->key.canonical(),
            .type = type,
            .pkg_path = pkg_path,
            .script = prod_entry.script,
            .platforms =
                util_platform_intersect(prod_entry.platforms, package->resolved_platforms),
        });
      }
    }
  }

  util_sort(infos, [](product_info const &a, product_info const &b) {
    return std::tie(a.product_name, a.provider_canonical) <
           std::tie(b.product_name, b.provider_canonical);
  });

  return infos;
}

std::vector<pkg *> engine::find_matches(std::string_view query) const {
  std::lock_guard const lock(mutex_);

  std::vector<pkg *> matches;
  for (auto const &[key, p] : packages_) {
    if (key.matches(query)) { matches.push_back(p.get()); }
  }

  return matches;
}

std::vector<pkg *> engine::packages() const {
  std::lock_guard const lock(mutex_);
  std::vector<pkg *> all;
  all.reserve(packages_.size());
  for (auto const &[key, p] : packages_) { all.push_back(p.get()); }
  return all;
}

void engine::start_pkg_thread(pkg *p, pkg_phase run_through) {
  // before_spawn runs exactly once, before the worker exists: the spec-fetch
  // counter must rise before the worker can decrement it.
  core_.start_task(p->key.canonical(), watermark_through(run_through), [this] {
    on_spec_fetch_start();
  });
}

void engine::extend_to_completion(pkg_key const &key) {
  core_.extend_to_done(key.canonical());
}

void engine::wait_for_completion(std::vector<pkg_key> const &keys) {
  bool failed{ false };
  for (auto const &key : keys) {
    std::string const canonical{ key.canonical() };
    try {
      core_.wait_at(canonical, core_.step_count(canonical));
    } catch (task_failed_error const &) { failed = true; }
  }
  if (failed) { throw_if_failed(); }
}

void engine::run_setup_pairs_for(pkg *parent, std::vector<std::string> const &pair_names) {
  // Pair name → task key; the selection closure guarantees every DEPENDS
  // target of a selected pair is itself selected.
  std::unordered_map<std::string, std::string> key_of;
  for (auto const &name : pair_names) {
    key_of.emplace(name, parent->key.canonical() + std::string{ kSetupPairInfix } + name);
  }

  for (auto const &name : pair_names) {
    std::string const &key{ key_of.at(name) };

    std::vector<task_engine::edge> sibling_edges;
    for (auto const &dep : parent->setup_pairs.at(name).depends) {
      sibling_edges.push_back({ key_of.at(dep), 1 });
    }

    // A pair's row is its package's row: `key` spells out options and pair, DISPLAY
    // doesn't.
    tui::section_handle const section{ tui::section_create() };
    tui::section_set_display(section, parent->display);

    task_engine::task_config cfg;
    cfg.key = key;
    cfg.step_count = 1;
    cfg.edges = [edges = std::move(sibling_edges)](int) { return edges; };
    cfg.step = [this, parent, name, section](int) {
      tui::log_ctx_scope const log_ctx{ parent->cfg->identity };
      run_setup_pair(parent, *this, name, section);
      tui::section_delete(section);  // the package's row is the outcome
      return false;
    };
    cfg.describe_error = [parent, name](std::string const &error) {
      return format_pkg_error(*parent->cfg, "SETUP." + name, error);
    };
    cfg.on_failed = [this, key, section] {
      tui::section_delete(section);
      log_failure(key);
    };

    if (!core_.ensure_task(std::move(cfg))) {
      throw_runtime_error({ "SETUP pair task key collides with existing task: ", key });
    }
  }

  // Edges are baked into each config, so start order is irrelevant.
  for (auto const &name : pair_names) { core_.start_task(key_of.at(name), 1); }

  // Wait for every pair so one bad pair doesn't mask the others; each reports itself, so
  // the package inherits only the first.
  std::exception_ptr first_error;
  for (auto const &name : pair_names) {
    try {
      core_.wait_at(key_of.at(name), 1);
    } catch (std::exception const &) {
      if (!first_error) { first_error = std::current_exception(); }
    }
  }
  if (first_error) { std::rethrow_exception(first_error); }
}

void engine::extend_dependencies_to_completion(pkg *p) {
  std::unordered_set<pkg_key> visited;
  extend_dependencies_recursive(p, visited);
}

std::filesystem::path const &engine::cache_root() const { return cache_.root(); }

manifest const *engine::get_manifest() const { return manifest_; }

std::filesystem::path engine::project_root() const {
  return manifest_ ? manifest_->project_root : std::filesystem::path{};
}

void engine::set_depot_index(package_depot_index idx) {
  depot_index_ = std::move(idx);
  depot_pre_set_ = true;
}

void engine::set_ignore_depot(bool ignore) { depot_ignored_ = ignore; }

void engine::set_vendor_plan(vendor_plan plan) {
  // Written before any worker exists and read-only after, so the vendor phase needs no
  // lock to read it from every package thread.
  for (auto const &[key, dest] : plan.dirs) {
    ENVY_TRACE(vendor_resolved,
               std::string{ key.identity() },
               .path = dest.dir.generic_string(),
               .origin = dest.overridden ? "override" : "derived");
  }
  vendor_plan_ = std::move(plan);
}

vendor_plan const *engine::vendor() const {
  return vendor_plan_ ? &*vendor_plan_ : nullptr;
}

void engine::set_quiet_idle_outcomes(bool quiet) { quiet_idle_outcomes_ = quiet; }
bool engine::quiet_idle_outcomes() const { return quiet_idle_outcomes_; }

void engine::set_export_config(export_phase_config cfg) {
  export_config_ = std::move(cfg);
}

export_phase_config const *engine::export_config() const {
  return export_config_ ? &*export_config_ : nullptr;
}

void engine::record_export_result(pkg_key const &key, std::string output_line) {
  std::lock_guard const lock{ mutex_ };
  export_results_[key.canonical()] = std::move(output_line);
}

std::string const *engine::get_export_result(pkg_key const &key) const {
  std::lock_guard const lock{ mutex_ };
  auto it{ export_results_.find(key.canonical()) };
  return it != export_results_.end() ? &it->second : nullptr;
}

package_depot_index const *engine::depot_index_for(pkg *p) {
  // Pre-set index (set before thread creation, safe to read without synchronization)
  if (depot_pre_set_) { return &*depot_index_; }

  if (depot_ignored_) { return nullptr; }

  if (!manifest_ || manifest_->package_depots.empty()) { return nullptr; }

  // Bootstrap: never consult the depot
  if (p->in_closure(pkg_closure::depot_bootstrap)) { return nullptr; }

  ensure_depot_task_started();

  auto const wait_start{ std::chrono::steady_clock::now() };

  // The #depot worker broadcasts the global condition on completion/failure;
  // mark_closure broadcasts when this package's exemption flips late
  // (it was wired into the depot's DEPENDS closure after blocking here).
  core_.wait_global([this, p] {
    return depot_state_ != task_state::NOT_READY ||
           p->in_closure(pkg_closure::depot_bootstrap);
  });

  bool const bootstrap{ p->in_closure(pkg_closure::depot_bootstrap) };
  bool const failed{ !bootstrap && depot_state_ == task_state::FAILED };
  ENVY_TRACE(depot_wait,
             p->cfg->identity,
             .duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - wait_start)
                                .count(),
             .result = bootstrap ? "bootstrap" : (failed ? "failed" : "ready"));

  if (bootstrap) { return nullptr; }
  if (failed) { core_.wait_at(kDepotTaskKey, 1); }  // throws what it died of
  return depot_index_ ? &*depot_index_ : nullptr;
}

void engine::ensure_depot_task_started() {
  std::call_once(depot_task_once_, [this] {
    task_engine::task_config cfg;
    cfg.key = kDepotTaskKey;
    cfg.step_count = 1;
    cfg.on_start = [this] {
      intern_depot_deps();
      for (auto const &[_, deps] : depot_fn_deps_) {
        for (pkg *dep : deps) { start_pkg_thread(dep, pkg_phase::completion); }
      }
    };
    cfg.edges = [this](int) {
      std::vector<task_engine::edge> edges;
      for (auto const &[_, deps] : depot_fn_deps_) {
        for (pkg *dep : deps) {
          edges.push_back({ dep->key.canonical(),
                            kDependencySatisfiedWatermark,
                            kDependencyRunThroughWatermark });
        }
      }
      return edges;
    };
    cfg.step = [this](int) {
      run_depot_step();
      return false;
    };
    cfg.describe_error = [](std::string const &e) { return "package depot: " + e; };
    cfg.on_failed = [this] {
      depot_state_ = task_state::FAILED;
      log_failure(kDepotTaskKey);
    };

    if (!core_.ensure_task(std::move(cfg))) {
      throw_runtime_error({ "depot task key collides with existing task" });
    }
    start_shared_task(kDepotTaskKey);
  });
}

std::vector<pkg *> engine::intern_closure(std::vector<std::string> const &depends,
                                          pkg_closure kind,
                                          std::string const &what,
                                          char const *reason) {
  std::vector<pkg *> deps;
  if (depends.empty()) { return deps; }  // no queries would name every package
  for (auto const *cfg : engine_resolve_targets(manifest_->packages, depends, what)) {
    deps.push_back(ensure_pkg(cfg));
    mark_closure(deps.back(), kind, reason);
  }
  return deps;
}

void engine::intern_depot_deps() {
  if (!depot_fn_deps_.empty()) { return; }
  for (auto const &src : manifest_->package_depots) {
    if (auto const *const fn{ std::get_if<manifest::depot_fetch_fn>(&src) }) {
      depot_fn_deps_.emplace_back(fn->lua_index,
                                  intern_closure(fn->depends,
                                                 pkg_closure::depot_bootstrap,
                                                 "package-depot",
                                                 "a PACKAGE_DEPOTS dependency"));
    }
  }
}

void engine::run_depot_step() {
  namespace fs = std::filesystem;

  scoped_path_cleanup const scratch{ [] {
    return platform::create_unique_temp_dir("envy-depot");
  } };
  fs::path const &depot_tmp{ scratch.path() };
  std::error_code ec;

  package_depot_index merged;

  std::vector<std::string> urls;
  for (auto const &src : manifest_->package_depots) {
    if (auto const *uri{ std::get_if<manifest::depot_uri>(&src) }) {
      urls.push_back(uri_anchor_local(uri->url, project_root()));
    }
  }
  merged.merge(package_depot_index::build(urls, depot_tmp));

  for (auto const &[lua_index, deps] : depot_fn_deps_) {
    std::vector<std::pair<std::string, std::string>> dep_paths;
    dep_paths.reserve(deps.size());
    for (pkg *dep : deps) {
      dep_paths.emplace_back(dep->cfg->identity, dep->pkg_path.string());
    }

    phase_context ctx{ .eng = this,
                       .p = nullptr,
                       .run_dir = depot_tmp,
                       .lock = nullptr,
                       .builtin_shell = true };
    auto const result{ manifest_->run_depot_fetch(lua_index, &ctx, depot_tmp, dep_paths) };

    if (auto const *text{ std::get_if<std::string>(&result) }) {
      // A file's name, from the tmp_dir FETCH ran in, is a path to depot manifest text;
      // anything else is the text. The author is trusted, so no SHA256 is required.
      std::string content{ *text };
      if (fs::path const file{ depot_tmp / *text };
          text->find('\n') == std::string::npos && fs::is_regular_file(file, ec)) {
        auto const data{ util_load_file(file) };
        content.assign(reinterpret_cast<char const *>(data.data()), data.size());
      }
      merged.merge(package_depot_index::build_from_text(content, false));
    } else {
      merged.merge(package_depot_index::build_from_entries(
          std::get<std::vector<depot_entry>>(result)));
    }
  }

  merged.anchor(project_root());
  depot_index_ = std::move(merged);
  depot_state_ = task_state::READY;
}

void engine::mark_closure(pkg *p, pkg_closure kind, std::string reason) {
  // The bit doubles as the visited set. It is set under the member's lock with the reason
  // and both checks, so a concurrent append or merge sees it or is seen by them.
  auto const bit{ static_cast<uint8_t>(kind) };
  std::vector<std::pair<pkg *, std::string>> work;
  work.emplace_back(p, std::move(reason));
  while (!work.empty()) {
    auto [member, why]{ std::move(work.back()) };
    work.pop_back();
    {
      std::lock_guard const deps_lock(member->deps_mutex);
      if (member->closures.fetch_or(bit) & bit) { continue; }
      member->closure_reasons[pkg_closure_index(kind)] = why;

      // Checked per member here as well as at declaration time, because a package can
      // complete spec_fetch as a root — registering its weak references and passing that
      // check — before anything pulls it into a closure. Only *unresolved* references
      // are a violation; one already resolved at an earlier barrier is wired and
      // ordered.
      auto const unresolved{ std::ranges::find_if(
          member->weak_references,
          [](auto const &wr) { return !wr.resolved; }) };
      if (unresolved != member->weak_references.end()) {
        throw_runtime_error({ pkg_closure_name(kind),
                              " must use strong dependencies: '",
                              member->cfg->identity,
                              "' holds a weak reference to '",
                              unresolved->query,
                              "' but runs outside the window where weak references "
                              "resolve" });
      }
      if (!member->spec_setup_selections.empty()) {
        throw_runtime_error(
            { late_setup_selection_error(*member, kind, member->spec_setup_selections) });
      }

      std::string const via{ "a dependency of '" + member->cfg->identity + "', " +
                             closure_reason(*member, kind) };
      for (auto const &[_, dep_info] : member->dependencies) {
        work.emplace_back(dep_info.p, via);
      }
    }

    // The bit is what releases a member already parked in a bootstrap wait, so
    // every kind wakes them; kAllClosures grows without another special case here.
    core_.notify_global();
  }
}

void engine::propagate_closures(pkg *from, pkg *to) {
  for (auto const kind : kAllClosures) {
    if (!from->in_closure(kind)) { continue; }
    std::string reason{ [&] {  // copied out: from's lock must not nest with to's
      std::lock_guard const deps_lock(from->deps_mutex);
      return "a dependency of '" + from->cfg->identity + "', " +
             closure_reason(*from, kind);
    }() };
    mark_closure(to, kind, std::move(reason));
  }
}

bundle *engine::register_bundle(std::string const &identity,
                                std::unordered_map<std::string, std::string> specs,
                                std::filesystem::path cache_path) {
  std::lock_guard const lock{ mutex_ };

  // Check if already registered
  auto it{ bundle_registry_.find(identity) };
  if (it != bundle_registry_.end()) { return it->second.get(); }

  // Create new bundle and register
  auto b{ std::make_unique<bundle>() };
  b->identity = identity;
  b->specs = std::move(specs);
  b->cache_path = std::move(cache_path);

  auto [insert_it, inserted]{ bundle_registry_.emplace(identity, std::move(b)) };
  return insert_it->second.get();
}

bundle *engine::find_bundle(std::string const &identity) const {
  std::lock_guard const lock{ mutex_ };
  auto it{ bundle_registry_.find(identity) };
  return it != bundle_registry_.end() ? it->second.get() : nullptr;
}

void engine::extend_dependencies_recursive(pkg *p, std::unordered_set<pkg_key> &visited) {
  if (!visited.insert(p->key).second) { return; }  // Already visited (cycle detection)

  // The observer traces the extension; doing it here too would double-report it.
  core_.extend_to_done(p->key.canonical());

  // Recursively extend all dependencies (snapshot: no nested pkg locks)
  auto const deps{ [&] {
    std::lock_guard const deps_lock(p->deps_mutex);
    std::vector<pkg *> snapshot;
    snapshot.reserve(p->dependencies.size());
    for (auto const &[_, dep_info] : p->dependencies) { snapshot.push_back(dep_info.p); }
    return snapshot;
  }() };
  for (auto *dep : deps) { extend_dependencies_recursive(dep, visited); }
}

#ifdef ENVY_UNIT_TEST
pkg_phase engine::get_pkg_target_phase(pkg_key const &key) const {
  return phase_from_watermark(core_.target(key.canonical()));
}
#endif

void engine::wait_for_resolution_phase() {
  core_.wait_global([this] { return pending_spec_fetches_ == 0; });
}

void engine::on_spec_fetch_start() { pending_spec_fetches_.fetch_add(1); }

void engine::on_spec_fetch_complete() {
  if (pending_spec_fetches_.fetch_sub(1) - 1 == 0) { core_.notify_global(); }
}

bool engine::builtin_shell_only(pkg const *p) const { return !p || p->in_any_closure(); }

bool engine::default_shell_known(pkg const *p) const {
  return !default_shell_decl_.is_function || builtin_shell_only(p);
}

resolved_shell engine::project_shell() {
  if (!default_shell_decl_.is_function) {
    return shell_resolve_default(&default_shell_decl_.value);
  }
  ensure_default_shell_task_started();
  core_.wait_global(
      [this] { return default_shell_state_.load() != task_state::NOT_READY; });
  if (default_shell_state_ == task_state::FAILED) { throw_if_failed(); }
  return shell_resolve_default(&default_shell_.value);
}

resolved_shell engine::default_shell(pkg const *p) {
  if (!default_shell_decl_.is_function) {
    return shell_resolve_default(&default_shell_decl_.value);
  }

  // Bootstrap work runs before the manifest shell can exist — every closure member
  // is either supplying that shell or running outside the window where it could —
  // and the manifest Lua state is one non-recursive mutex, so evaluating the shell
  // can never nest inside itself either (phase_context::builtin_shell covers that).
  if (builtin_shell_only(p)) { return shell_resolve_default(nullptr); }

  ensure_default_shell_task_started();

  // The #default_shell worker broadcasts on publish/failure; mark_closure broadcasts
  // when this package's exemption flips late (it was wired into a bootstrap closure
  // after blocking here). Atomic reads only: the watchdog evaluates this too.
  core_.wait_global([this, p] {
    return default_shell_state_.load() != task_state::NOT_READY || builtin_shell_only(p);
  });

  if (builtin_shell_only(p)) { return shell_resolve_default(nullptr); }
  if (default_shell_state_ == task_state::FAILED) {
    core_.wait_at(kDefaultShellTaskKey, 1);  // throws what it died of
  }
  return shell_resolve_default(&default_shell_.value);
}

std::string engine::hashed_shell(pkg const &p) {
  default_shell_decl const &d{ default_shell_decl_ };
  if (!p.runs_scripts || (d.is_function && builtin_shell_only(&p))) { return {}; }
  if (adopted_shell_) { return adopted_shell_->key; }
  if (!d.is_function || !d.depends.empty()) { return d.key; }
  default_shell(&p);
  return default_shell_.key;
}

std::optional<default_shell_decl> engine::shell_for_children(pkg *p) {
  default_shell_decl const &d{ default_shell_decl_ };
  if (adopted_shell_ || !d.is_function) { return adopted_shell_ ? adopted_shell_ : d; }
  if (builtin_shell_only(p)) { return std::nullopt; }
  settle_default_shell(p);
  if (default_shell_state_ != task_state::READY) { return std::nullopt; }
  return default_shell_decl{ .value = default_shell_.value,
                             .key = d.depends.empty() ? default_shell_.key : d.key };
}

void engine::settle_default_shell(pkg *p) {
  if (pkg_shell_above(*this)) { return; }  // it waits on this call: only a script may ask
  try {
    default_shell(p);
  } catch (task_failed_error const &e) {
    if (e.origin.empty()) { throw; }  // cancelled, and so is p
  }
}

void engine::intern_default_shell_deps() {
  if (!default_shell_decl_.is_function || default_shell_decl_.depends.empty()) { return; }
  if (!default_shell_deps_.empty()) { return; }  // the identities never change

  // DEPENDS names packages the manifest already declares, as PACKAGE_DEPOTS does.
  default_shell_deps_ = intern_closure(default_shell_decl_.depends,
                                       pkg_closure::default_shell,
                                       "DEFAULT_SHELL",
                                       "a DEFAULT_SHELL dependency");
}

void engine::ensure_default_shell_task_started() {
  std::call_once(default_shell_task_once_, [this] {
    task_engine::task_config cfg;
    cfg.key = kDefaultShellTaskKey;
    cfg.step_count = 1;
    // Started here, not in resolve_graph, so a run that never asks for a shell never
    // builds the interpreter; to completion, since nothing else ratchets these.
    cfg.on_start = [this] {
      intern_default_shell_deps();  // no-op after resolve_graph, which does it first
      ENVY_TRACE(default_shell_resolving,
                 kDefaultShellConsumerIdentity,
                 .depends = static_cast<std::int64_t>(default_shell_deps_.size()));
      for (pkg *dep : default_shell_deps_) {
        start_pkg_thread(dep, pkg_phase::completion);
      }
    };
    cfg.edges = [this](int) {
      std::vector<task_engine::edge> edges;
      edges.reserve(default_shell_deps_.size());
      for (pkg *dep : default_shell_deps_) {
        edges.push_back({ dep->key.canonical(),
                          kDependencySatisfiedWatermark,
                          kDependencyRunThroughWatermark });
      }
      return edges;
    };
    cfg.step = [this](int) {
      run_default_shell_step();
      return false;
    };
    cfg.describe_error = [](std::string const &e) { return "DEFAULT_SHELL: " + e; };
    cfg.on_failed = [this] {
      default_shell_state_ = task_state::FAILED;
      log_failure(kDefaultShellTaskKey);
    };

    if (!core_.ensure_task(std::move(cfg))) {
      throw_runtime_error({ "DEFAULT_SHELL task key collides with existing task" });
    }
    start_shared_task(kDefaultShellTaskKey);
  });
}

void engine::start_shared_task(char const *key) {
  try {
    core_.start_task(key, 1);
  } catch (std::exception const &) {}  // it is failed: every waiter gets the reason
}

void engine::run_default_shell_step() {
  if (!adopted_shell_ && pkg_shell_above(*this)) {
    throw_runtime_error(
        { "DEFAULT_SHELL's function runs an envy that needs DEFAULT_SHELL: "
          "to use a package there, name it in DEPENDS" });
  }

  // A manifest-wide shell has no package of its own to authorize against, so it gets
  // one: a consumer holding an edge to each DEPENDS entry, wired through the same
  // path as everyone else's. It is deliberately absent from packages_ — never
  // scheduled, matched, or reported — and sits at completion because this task's own
  // edges have already carried every DEPENDS entry through setup.
  pkg_cfg const *const consumer_cfg{ pkg_cfg::pool()->emplace(
      kDefaultShellConsumerIdentity,
      pkg_cfg::source_t{ pkg_cfg::weak_ref{} },
      std::string{},
      std::optional<pkg_phase>{},
      nullptr,
      nullptr,
      std::vector<pkg_cfg *>{},
      std::optional<std::string>{},
      manifest_->manifest_path) };

  default_shell_consumer_ = make_pkg(consumer_cfg, tui::kInvalidSection, {});
  default_shell_consumer_->current_phase = pkg_phase::completion;
  mark_closure(default_shell_consumer_.get(), pkg_closure::default_shell);

  for (pkg *dep : default_shell_deps_) {
    wire_dependency(default_shell_consumer_.get(), dep, pkg_phase::spec_fetch);
  }

  // The manifest's directory, not the CWD: DEFAULT_SHELL belongs to the project, and a
  // command anchored elsewhere (--project, --manifest) would otherwise run it in the
  // caller's tree -- the same cwd SETUP verbs get, and the root's envy.PROJECT_ROOT.
  phase_context ctx{ .eng = this,
                     .p = default_shell_consumer_.get(),
                     .run_dir = manifest_->project_root,
                     .lock = nullptr,
                     .builtin_shell = true };
  default_shell_ =
      adopted_shell_ ? *adopted_shell_ : manifest_->run_default_shell_fn(&ctx);
  default_shell_state_ = task_state::READY;

  ENVY_TRACE(default_shell_resolved,
             kDefaultShellConsumerIdentity,
             .shell = std::string{
                 shell_kind_name(shell_resolve_default(&default_shell_.value)) });

  if (default_shell_decl_.depends.empty()) { return; }  // keyed by what it returned
  std::vector<std::string> unseen;
  for (auto const &name : default_shell_.read_env) { unseen.push_back("$" + name); }
  for (auto const &file : default_shell_.read_files) {
    auto const &keyed{ default_shell_decl_.keyed_files };
    if (std::ranges::find(keyed, file) == keyed.end() &&
        !util_path_inside(file, cache_root())) {  // else a dependency's, so in its hash
      unseen.push_back(util_path_to_utf8(file));
    }
  }
  if (unseen.empty()) { return; }
  tui::warn(
      "DEFAULT_SHELL reads %s in a function with DEPENDS, which no package's hash "
      "sees: a change rebuilds nothing. Read it outside the function instead.",
      util_join(unseen).c_str());
}

resolved_shell pkg_default_shell(pkg *p) {
  return p && p->eng ? p->eng->default_shell(p) : shell_resolve_default(nullptr);
}

std::optional<resolved_shell> pkg_known_shell(pkg *p) {
  if (p && p->eng && !p->eng->default_shell_known(p)) { return std::nullopt; }
  return pkg_default_shell(p);  // returns immediately here
}

void engine::process_fetch_dependencies(pkg *p) {
  // Process fetch dependencies - added to dependencies map with needed_by=spec_fetch
  // The per-step edge query handles blocking automatically
  for (auto *fetch_dep_cfg : p->cfg->source_dependencies) {
    // A bundle package's parent is fixed where the bundle is declared: the declaring
    // spec, whose Lua state holds the custom fetch function, or null for a
    // manifest-declared bundle, whose fetch function lives in the manifest. Never
    // re-parent it to a consumer — every spec pulled from the bundle is blocked on it
    // here, so its Lua state is by definition not loaded yet, and the bundle's own
    // worker may be reading parent concurrently.
    if (!fetch_dep_cfg->is_bundle()) {
      fetch_dep_cfg->parent = p->cfg;  // Set parent pointer for custom fetch lookup
    }

    // pkg_cfg::parse_fetch_dependency rejects weak fetch prerequisites, so every
    // entry here has a source. Programmatic construction bypasses that parse, so
    // assert it rather than fall through to ensure_pkg with no source.
    if (fetch_dep_cfg->is_weak_reference()) {
      throw_runtime_error({ "source.dependencies entry '",
                            fetch_dep_cfg->identity,
                            "' in spec '",
                            p->cfg->identity,
                            "' must be a strong reference" });
    }

    pkg *fetch_dep{ ensure_pkg(fetch_dep_cfg) };

    // This package runs its whole ladder during graph resolution, so nothing in its
    // closure may hold a weak reference. Mark before starting its worker, so its own
    // wire_dependency_graph sees the flag.
    mark_closure(fetch_dep,
                 pkg_closure::fetch,
                 "a source.dependencies prerequisite of '" + p->cfg->identity + "'");

    // The edge query will block spec_fetch on it.
    wire_dependency(p, fetch_dep, pkg_phase::spec_fetch, "Fetch dependency");

    // An explicit `product` on the entry additionally pins the name to this
    // provider, so envy.product reports a mismatch instead of silently reading
    // whichever package the registry happens to hold.
    if (fetch_dep_cfg->product.has_value()) {
      std::lock_guard const deps_lock(p->deps_mutex);
      auto const [it, inserted]{ p->product_dependencies.emplace(
          *fetch_dep_cfg->product,
          pkg::product_dependency{ .name = *fetch_dep_cfg->product,
                                   .needed_by = pkg_phase::spec_fetch,
                                   .provider = fetch_dep,
                                   .constraint_identity = fetch_dep_cfg->identity }) };
      if (!inserted && it->second.provider != fetch_dep) {
        throw_runtime_error({ "Duplicate product dependency '",
                              *fetch_dep_cfg->product,
                              "' in spec '",
                              p->cfg->identity,
                              "'" });
      }
    }

    start_pkg_thread(fetch_dep, pkg_phase::completion);
  }
}

namespace {

std::vector<pkg_cfg const *> filter_platform(std::vector<pkg_cfg const *> cfgs,
                                             platform_target on) {
  std::erase_if(cfgs, [&](auto const *cfg) {
    return !util_platform_matches(cfg->platforms, on);
  });
  return cfgs;
}

}  // namespace

std::vector<pkg_cfg const *> engine_filter_host_platform(
    std::vector<pkg_cfg const *> const &cfgs) {
  return filter_platform(cfgs, platform::host());
}

std::vector<foreign_platform> engine_foreign_platforms(manifest const &m) {
  auto const roots_on{ [&](platform_target on) {
    return filter_platform({ m.packages.begin(), m.packages.end() }, on);
  } };
  std::vector<foreign_platform> found{ { platform::host(), roots_on(platform::host()) } };
  for (auto const on : kEnvyReleaseTargets) {
    auto roots{ roots_on(on) };
    if (!roots.empty() &&
        std::ranges::find(found, roots, &foreign_platform::roots) == found.end()) {
      found.push_back({ on, std::move(roots) });
    }
  }
  found.erase(found.begin());
  return found;
}

bool engine_visit_foreign(cache &c,
                          manifest const &m,
                          std::vector<foreign_platform> const &platforms,
                          bool ignore_depot,
                          function_ref<void(engine &)> visit) {
  bool complete{ true };
  fetch_once_scope const once;  // no server this host doesn't need may keep it waiting
  for (auto const &[on, roots] : platforms) {
    std::string const name{ std::string{ on.os } + "-" + std::string{ on.arch } };
    engine eng{ c, &m, on };
    eng.set_quiet_idle_outcomes(true);
    eng.set_ignore_depot(ignore_depot);
    auto const guess{ [&](function_ref<void()> step) {
      try {
        step();
      } catch (unresolved_reference_error const &e) {
        // Specs load as this host's: one of its branches may name a package only it has.
        tui::debug("resolve: %s: %s", name.c_str(), e.what());
      } catch (std::exception const &e) {
        complete = false;
        tui::warn("%s: its packages' products may be incomplete here: %s",
                  name.c_str(),
                  e.what());
      }
    } };
    guess([&] { eng.resolve_graph(roots); });
    guess([&] { visit(eng); });  // whatever did load
    for (pkg const *p : eng.packages()) { tui::section_delete(p->tui_section); }
  }
  return complete;
}

std::vector<pkg_cfg const *> engine_resolve_targets(
    std::vector<pkg_cfg *> const &packages,
    std::vector<std::string> const &queries,
    std::string const &cmd_name) {
  if (queries.empty()) {
    return engine_filter_host_platform({ packages.begin(), packages.end() });
  }

  std::vector<pkg_cfg const *> targets;
  for (auto const &query : queries) {
    pkg_cfg const *const target{
      manifest_match_query(packages, query, cmd_name, platform::host())
    };
    if (!target) {
      throw_runtime_error(
          { cmd_name, ": '", query, "' is not available on this platform" });
    }
    targets.push_back(target);
  }

  return targets;
}

std::vector<std::string> engine::failure_messages() const {
  std::vector<std::string> msgs;
  std::vector<std::string> cancelled;  // worth a line only when nothing says why
  for (auto const &f : core_.collect_failures()) {
    (f.error.empty() ? cancelled : msgs)
        .push_back(f.error.empty() ? "Package failed: " + f.key : f.error);
  }
  if (msgs.empty()) { msgs = std::move(cancelled); }
  util_sort(msgs);
  msgs.erase(std::ranges::unique(msgs).begin(), msgs.end());
  return msgs;
}

void engine::throw_if_failed() {
  run_failures report{ failure_messages() };
  if (report.unsaid.empty()) { return; }

  std::vector<std::string> failed;
  std::vector<std::string> skipped;
  for (auto const &f : core_.collect_failures()) {
    if (f.error.empty()) { continue; }  // cancelled
    auto const infix{ setup_pair_at(f.key) };
    std::string const subject{ f.key.substr(0, infix) };
    if (is_engine_task_key(subject)) {
      if (f.origin.empty()) { failed.push_back(subject.substr(1)); }
    } else if (f.origin.empty()) {
      failed.push_back(subject + " (" +
                       (infix == std::string::npos
                            ? last_verb(find_exact(pkg_key{ subject }))
                            : "SETUP." + f.key.substr(infix + kSetupPairInfix.size())) +
                       ")");
    } else if (infix == std::string::npos &&
               !f.origin.starts_with(subject + std::string{ kSetupPairInfix })) {
      skipped.push_back(subject);
    }
  }
  util_sort(failed);
  util_sort(skipped);

  {
    std::lock_guard const lock(mutex_);
    std::erase_if(report.unsaid, [this](std::string const &msg) {
      return !logged_failures_.insert(msg).second;
    });
  }
  report.unsaid.push_back(
      "failed: " + util_join(failed) +
      (skipped.empty() ? std::string{} : "; skipped: " + util_join(skipped)));
  throw report;
}

void engine::run_full(std::vector<pkg_cfg const *> const &roots) {
  resolve_graph(engine_filter_host_platform(roots));  // a throw: ~task_engine fails, joins
  deploy_refresh(*this);
  run_to_completion();
}

std::vector<std::string> engine::resolved_roots() const {
  std::lock_guard const lock(mutex_);
  return resolved_roots_;
}

void engine::run_to_completion() {
  std::unordered_set<pkg_key> wanted;
  for (auto const &root : resolved_roots()) {
    extend_dependencies_recursive(find_exact(pkg_key{ root }), wanted);
  }
  core_.wait_idle();  // DEFAULT_SHELL's packages too, but only their users fail with them
  if (std::ranges::any_of(wanted, [&](pkg_key const &key) {
        return core_.failed(key.canonical());
      })) {
    throw_if_failed();
  }
}

void engine::register_products(pkg *p) {
  // Snapshot names under deps_mutex, publish under mutex_ — sequential, never
  // nested, so this never inverts the resolution loop's mutex_ → deps_mutex
  // order. Sorted so a package declaring several colliding products always
  // reports the same one first.
  auto const names{ [&] {
    std::vector<std::pair<std::string, bool>> n;
    std::lock_guard const deps_lock(p->deps_mutex);
    n.reserve(p->products.size());
    for (auto const &[product_name, entry] : p->products) {
      n.emplace_back(product_name, entry.admits(target_, p->resolved_platforms));
    }
    util_sort(n);
    return n;
  }() };

  if (names.empty()) { return; }

  std::lock_guard const lock(mutex_);
  for (auto const &[product_name, here] : names) {
    auto const [it, inserted]{ product_registry_.emplace(product_name,
                                                         product_provider{ p, here }) };
    product_provider &held{ it->second };
    if (inserted || held.p == p) { continue; }

    // One provider per platform. Another platform's rule breaks there, not here: its specs
    // ran as this host's, so its graph is a guess.
    if (!here || !held.here || target_ != platform::host()) {
      if (here != held.here ? here : p->key.canonical() < held.p->key.canonical()) {
        held = { p, here };
      }
      continue;
    }

    // Whichever provider registered first is scheduling-dependent; name them in
    // sorted order so the message is reproducible.
    std::string const &a{ held.p->key.canonical() };
    std::string const &b{ p->key.canonical() };
    throw_runtime_error({ "Product '",
                          product_name,
                          "' provided by multiple specs: ",
                          (a < b ? a + ", " + b : b + ", " + a) });
  }
}

void engine::validate_product_fallbacks() {
  std::vector<std::pair<pkg *, pkg::weak_reference *>> to_validate;

  {
    std::lock_guard const lock(mutex_);
    for (auto &[_, package] : packages_) {
      // weak_references is deps_mutex-guarded; hold it while iterating, like the
      // sibling validators do.
      std::lock_guard const deps_lock(package->deps_mutex);
      for (auto &wr : package->weak_references) {
        if (wr.is_product && wr.fallback && wr.resolved) {
          to_validate.emplace_back(package.get(), &wr);
        }
      }
    }
  }

  std::vector<std::string> errors;

  for (auto const &[p, wr] : to_validate) {
    if (!product_util_closure_provider(wr->resolved, wr->query, true)) {
      errors.push_back("Fallback for product '" + wr->query + "' in spec '" +
                       p->cfg->identity + "' resolved to '" + wr->resolved->cfg->identity +
                       "', which does not provide product transitively");
    }
  }

  if (!errors.empty()) {
    std::ostringstream oss;
    for (size_t i{ 0 }; i < errors.size(); ++i) {
      if (i) { oss << "\n"; }
      oss << errors[i];
    }
    throw_runtime_error({ oss.str() });
  }
}

void engine::validate_product_commands() {
  // The checks a run makes: every placeholder a product its provider may name, no cycle,
  // no command embedded mid-element, no NUL. Only
  // commands this host can run: a spec may declare a platform's interpreter only there.
  std::vector<std::pair<pkg *, std::string>> commands;
  {
    std::lock_guard const lock(mutex_);
    for (auto &[_, package] : packages_) {
      if (!package->spec_fetch_completed) { continue; }  // half-loaded; each render checks
      std::lock_guard const deps_lock(package->deps_mutex);
      for (auto const &[name, entry] : package->products) {
        if (entry.is_command() && entry.admits(target_, package->resolved_platforms)) {
          commands.emplace_back(package.get(), name);
        }
      }
    }
  }
  util_sort(commands, [](auto const &a, auto const &b) {  // a stable error order
    return std::tie(a.first->key, a.second) < std::tie(b.first->key, b.second);
  });

  std::unordered_set<std::string> validated;  // each command walks once, however spliced
  std::string errors;
  for (auto const &[p, name] : commands) {
    try {
      product_util_validate(p, name, project_root(), validated);
    } catch (std::exception const &e) {
      errors += errors.empty() ? "" : "\n";
      errors += e.what();
    }
  }
  if (!errors.empty()) { throw_runtime_error({ errors }); }
}

void engine::validate_setup_selections() {
  // A weak reference may select SETUP pairs on whatever package it resolves to.
  // A selection only makes sense if the resolved package runs a setup phase and
  // declares the named pair. Validate once, after the graph is fully resolved
  // (all spec_fetches complete, so type/setup_pairs are populated), so the
  // author sees a precise error before any fetch/build work begins.
  std::vector<std::pair<pkg *, pkg::weak_reference *>> to_validate;
  {
    std::lock_guard const lock(mutex_);
    for (auto &[_, package] : packages_) {
      // weak_references is deps_mutex-guarded; take it while iterating to match
      // resolve_weak_references (no mutators run at this point, but keep the
      // discipline consistent).
      std::lock_guard const deps_lock(package->deps_mutex);
      for (auto &wr : package->weak_references) {
        if (!wr.setup.empty() && wr.resolved) {
          to_validate.emplace_back(package.get(), &wr);
        }
      }
    }
  }

  std::vector<std::string> errors;

  for (auto const &[requester, wr] : to_validate) {
    pkg *const target{ wr->resolved };
    std::string const context{ "spec '" + requester->cfg->identity +
                               "' weak-depends on '" + wr->query + "' (resolved to '" +
                               target->cfg->identity + "')" };

    // (a) target must actually run a setup phase (see run_setup_phase).
    if (target->type != pkg_type::CACHE_MANAGED &&
        target->type != pkg_type::USER_MANAGED) {
      for (auto const &name : wr->setup) {
        errors.push_back(context + " selects SETUP pair '" + name +
                         "', but that package runs no setup phase");
      }
      continue;
    }

    // (b) every selected pair must be declared by the resolved package.
    for (auto const &name : wr->setup) {
      if (target->setup_pairs.contains(name)) { continue; }
      std::string detail{ target->setup_pairs.empty() ? "it declares no SETUP pairs"
                                                      : "declared pairs:" };
      for (auto const &[pair_name, _] : target->setup_pairs) { detail += " " + pair_name; }
      errors.push_back(context + " selects SETUP pair '" + name + "', but " + detail);
    }
  }

  if (!errors.empty()) {
    std::ostringstream oss;
    for (size_t i{ 0 }; i < errors.size(); ++i) {
      if (i) { oss << "\n"; }
      oss << errors[i];
    }
    throw_runtime_error({ oss.str() });
  }
}

bool engine::load_rest_of_manifest() {
  if (std::exchange(whole_manifest_, true) || !manifest_) { return false; }

  auto const &entries{ manifest_->packages };
  auto const rest{ filter_platform({ entries.begin(), entries.end() }, target_) };
  for (auto const *cfg : rest) { ensure_pkg(cfg); }  // SETUP selections, before any runs
  for (auto const *cfg : rest) {
    start_pkg_thread(find_exact(pkg_key{ *cfg }), pkg_phase::spec_fetch);
  }
  return true;
}

engine::weak_pass engine::resolve_weak_references() {
  struct reference {
    pkg *p;
    pkg::weak_reference *wr;
    pkg *provider;  // a product's, as this pass found the graph
  };

  // No spec_fetch is in flight, so what the graph's specs depend on is in it.
  std::vector<pkg *> graph{ packages() };
  util_sort(graph, [](pkg const *a, pkg const *b) {  // the first to fall back decides what
    return a->key.canonical() < b->key.canonical();  // the rest share
  });

  auto const unresolved{ [&] {
    std::vector<reference> out;
    std::lock_guard const lock(mutex_);
    for (pkg *p : graph) {
      std::lock_guard const deps_lock(p->deps_mutex);
      for (auto &wr : p->weak_references) {
        if (wr.resolved) { continue; }
        auto const it{ wr.is_product ? product_registry_.find(wr.query)
                                     : product_registry_.end() };
        // Whatever the entry's platforms: they pick no edge.
        out.push_back({ p, &wr, it == product_registry_.end() ? nullptr : it->second.p });
      }
    }
    // Before any a later spec brought in, which may want what these have yet to start.
    auto const waited{ [](reference const &r) { return r.wr->deferred; } };
    if (std::ranges::any_of(out, waited)) { std::erase_if(out, std::not_fn(waited)); }
    return out;
  }() };

  // Its answer can be anywhere in there, and so can what makes a package one a
  // DEFAULT_SHELL function doesn't reach, which its hash says.
  if ((!unresolved.empty() || default_shell_decl_.is_function) &&
      load_rest_of_manifest()) {
    return { .resolved = 1 };
  }

  // The other packages `wr` names. A bundle has no payload of its own: it answers only a
  // reference nothing else can.
  auto const has_options{ [](pkg const *p, pkg::weak_reference const &wr) {
    return wr.options == "{}" || p->cfg->serialized_options == wr.options;
  } };
  auto const matches_of{ [&](pkg const *consumer, pkg::weak_reference const &wr) {
    std::vector<pkg *> matches;
    for (pkg *p : graph) {
      if (p != consumer && p->key.matches(wr.query) && has_options(p, wr)) {
        matches.push_back(p);
      }
    }
    auto const is_bundle{ [](pkg const *p) { return p->cfg->is_bundle(); } };
    if (wr.fallback || !std::ranges::all_of(matches, is_bundle)) {
      std::erase_if(matches, is_bundle);
    }
    return matches;
  } };

  // One after another: a later reference sees the fallbacks earlier ones added.
  weak_pass result;
  std::vector<pkg *> started;
  for (auto const &[p, wr, provider] : unresolved) {
    auto const matches{ !wr->is_product ? matches_of(p, *wr)
                        : provider      ? std::vector{ provider }
                                        : std::vector<pkg *>{} };
    std::string const options{ wr->options == "{}" ? std::string{} : wr->options };
    std::string const what{ (wr->is_product ? "Product '" + wr->query
                                            : "Reference '" + wr->query + options) +
                            "' in spec '" + p->cfg->identity + "' " };
    if (matches.size() > 1) {
      std::vector<std::string> names;
      for (pkg const *q : matches) { names.push_back(q->key.canonical()); }
      util_sort(names);
      result.unusable.push_back(what + "is ambiguous: " + util_join(names));
      continue;
    }
    if (matches.empty() && !wr->fallback) {
      result.missing.push_back(what + "was not found");
      continue;
    }
    // The next pass answers, once that spec has loaded and named its products.
    if (matches.empty() && wr->is_product &&
        std::ranges::any_of(started, [&](pkg const *q) {
          return q->cfg->identity == wr->fallback->identity;
        })) {
      wr->deferred = true;
      continue;
    }
    if (!matches.empty() && !wr->constraint_identity.empty() &&
        (matches.front()->cfg->identity != wr->constraint_identity ||
         !has_options(matches.front(), *wr))) {
      result.unusable.push_back(what + "must come from '" + wr->constraint_identity +
                                options + "', but provider is '" +
                                matches.front()->key.canonical() + "'");
      continue;
    }

    pkg *const dep{ [&] {
      if (!matches.empty()) { return matches.front(); }
      wr->fallback->parent = p->cfg;
      return ensure_pkg(wr->fallback);
    }() };
    if (std::ranges::find(graph, dep) == graph.end()) { graph.push_back(dep); }
    wire_dependency(p, dep, wr->needed_by);
    merge_setup_selection(dep, wr->setup, p->cfg);
    record_resolution(p, wr, dep);
    trace_product_resolution(p, wr, dep, matches.empty() ? "fallback" : "registry");
    ++result.resolved;
    started.push_back(dep);
  }

  // A match can be interned but unstarted (DEFAULT_SHELL.DEPENDS is), and an edge only
  // ratchets a target: it never spawns the worker that would satisfy it.
  for (pkg *dep : started) { start_pkg_thread(dep, pkg_phase::spec_fetch); }
  return result;
}

void engine::resolve_graph(std::vector<pkg_cfg const *> const &roots, bool alone) {
  resolving_ = true;
  whole_manifest_ = alone;

  // Register all roots before starting any thread so every manifest cfg's
  // SETUP selection is merged before a dependency thread can race ensure_pkg.
  std::vector<pkg *> root_pkgs;
  root_pkgs.reserve(roots.size());
  for (auto const *cfg : roots) { root_pkgs.push_back(ensure_pkg(cfg)); }
  {
    std::lock_guard const lock(mutex_);
    for (pkg const *p : root_pkgs) { resolved_roots_.push_back(p->key.canonical()); }
  }

  // After root registration (its ensure_pkg calls may name the same packages) but
  // before any worker exists, so no string verb can outrun the shell's carve-out.
  // Only their specs load here: the #default_shell task runs them, for the first package
  // that needs it. Not in another platform's graph: DEFAULT_SHELL is this host's.
  bool const host{ target_ == platform::host() };
  if (host) { intern_default_shell_deps(); }
  if (host && default_shell_decl_.is_function && manifest_) {
    try {  // marked whether or not a depot is consulted: their hashes say which shell ran
      intern_depot_deps();
    } catch (std::exception const &) { depot_fn_deps_.clear(); }  // #depot's to report
  }

  for (pkg *p : root_pkgs) { start_pkg_thread(p, pkg_phase::spec_fetch); }
  for (pkg *p : default_shell_deps_) { start_pkg_thread(p, pkg_phase::spec_fetch); }

  auto const joined{ [](std::vector<std::string> messages) {
    util_sort(messages);
    return util_join(messages, "\n");
  } };
  size_t iteration{ 0 };
  while (true) {
    ++iteration;
    wait_for_resolution_phase();

    if (auto errors{ failure_messages() }; !errors.empty()) {
      core_.fail_all();
      throw run_failures{ std::move(errors) };
    }

    // No registry sweep here: register_products publishes at each package's own
    // spec_fetch completion, so by this barrier the registry already holds
    // everything a sweep would have found.
    weak_pass pass{ resolve_weak_references() };

    if (host && !pass.unusable.empty()) {
      core_.fail_all();
      throw_runtime_error({ joined(std::move(pass.unusable)) });
    }
    if (pass.resolved) { continue; }

    std::ranges::move(pass.unusable, std::back_inserter(pass.missing));  // a guess's
    if (pass.missing.empty()) { break; }

    core_.fail_all();
    std::string const count{ std::to_string(pass.missing.size()) };
    throw unresolved_reference_error{ joined(std::move(pass.missing)) +
                                      "\nDependency resolution made no progress at "
                                      "iteration " +
                                      std::to_string(iteration) + " with " + count +
                                      " unresolved references" };
  }

  if (host) {  // another platform's graph never runs, and is a guess
    validate_product_fallbacks();
    validate_product_commands();  // runs its functions
    validate_setup_selections();
  }
  resolving_ = false;
}

}  // namespace envy
