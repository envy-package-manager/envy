#pragma once

#include "bundle.h"
#include "cache.h"
#include "package_depot.h"
#include "pkg_cfg.h"
#include "pkg_key.h"
#include "pkg_phase.h"
#include "platform.h"
#include "product_value.h"
#include "shell.h"
#include "task_engine.h"
#include "tui.h"
#include "util.h"
#include "vendor.h"

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace envy {

struct manifest;
struct pkg;
enum class pkg_closure : uint8_t;

enum class pkg_type {
  UNKNOWN,        // Not yet determined or failed
  CACHE_MANAGED,  // Package produces cached artifacts (has fetch)
  USER_MANAGED,   // Package managed by user (has check/install, no cache artifacts)
  BUNDLE_ONLY     // Pure bundle dependency (no spec, just bundle for envy.loadenv_spec())
};

struct export_phase_config {
  std::filesystem::path output_dir;
  std::optional<std::string> depot_prefix;
  bool explicitly_requested{ false };
  std::unordered_set<pkg_key> export_targets;
};

struct product_info {
  std::string product_name;
  product_value value;             // as declared: a command unrendered
  std::string provider_canonical;  // Full canonical identity with options
  pkg_type type;
  std::filesystem::path pkg_path;
  bool script = true;
  std::vector<std::string> platforms;  // Effective constraint (empty = all)
};

// resolve_graph found no package for a weak reference. A resolution of some roots throws
// it when the provider is a root it left out, so callers resolving subsets catch it by
// type.
class unresolved_reference_error : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Every failure of a run, each once. what() joins them all; `unsaid` is what the CLI still
// has to print, since a failure with siblings still running is logged as it happens.
class run_failures : public std::runtime_error {
 public:
  explicit run_failures(std::vector<std::string> messages)
      : std::runtime_error{ util_join(messages, "\n") }, unsaid{ std::move(messages) } {}

  std::vector<std::string> unsaid;
};

// Domain adapter over task_engine: packages are tasks whose steps are the
// pkg_phase ladder; SETUP pairs are one-step tasks spawned by their package's
// setup phase. All envy semantics (spec parsing, weak-reference/product
// resolution, registries) live here; scheduling lives in task_engine.
class engine : unmovable {
 public:
  // `target`: the platform whose graph this resolves; only the host's may run.
  engine(cache &cache,
         manifest const *manifest = nullptr,
         platform_target target = platform::host());
  ~engine();

  platform_target target() const { return target_; }

  pkg *ensure_pkg(pkg_cfg const *cfg);

  pkg *find_exact(pkg_key const &key) const;
  std::vector<pkg *> find_matches(std::string_view query) const;
  std::vector<pkg *> packages() const;  // every interned package, in map order
  // The package providing `product_name` on this host; null if only other platforms' do.
  pkg *find_product_provider(std::string const &product_name) const;
  std::vector<product_info> collect_all_products() const;

  // The only place pkg::dependencies gains an entry. Under mutex_ (so two workers
  // cannot both pass the check and then both insert): refuses an edge whose target
  // already reaches `parent`, naming the cycle path; refuses an identity already
  // bound to a different package, since the map and the Lua API are identity-keyed;
  // otherwise inserts, or merges `needed_by` downward. Then carries `parent`'s
  // closure memberships to `dep`. `kind` prefixes the cycle message.
  void wire_dependency(pkg *parent,
                       pkg *dep,
                       pkg_phase needed_by,
                       std::string_view kind = "Dependency");

  // Start the package's worker (idempotent) and ratchet its target so it runs
  // through `run_through` inclusive.
  void start_pkg_thread(pkg *p, pkg_phase run_through);

  // Ratchet a package's target to full completion (no wait).
  void extend_to_completion(pkg_key const &key);

  // Block until every package has completed or failed; throws run_failures.
  void wait_for_completion(std::vector<pkg_key> const &keys);

  // Spawn one single-step task per selected SETUP pair of `parent` (sibling
  // DEPENDS become edges), wait for all of them, and re-throw the first failure
  // (each pair stores and reports its own). Called by the parent's setup phase.
  void run_setup_pairs_for(pkg *parent, std::vector<std::string> const &pair_names);

  // Shell for `p`'s string verbs. A DEFAULT_SHELL function is evaluated on first
  // use — never at construction, where no package exists to own the interpreter
  // dependency — by the single-step "#default_shell" task, whose edges hold it
  // until DEPENDS is installed; the result is published once for the run. A null
  // `p`, or one in ANY bootstrap closure, gets the platform built-in instead:
  // that work runs before the manifest shell can exist. Throws the evaluation
  // failure to every caller.
  resolved_shell default_shell(pkg const *p);

  // Waits until default_shell(p) answers at once: for a caller about to take a lock whose
  // code may never ask, so a failure is left to whoever does.
  void settle_default_shell(pkg *p);

  // The shell for the project's own text (COMMANDS strings): DEFAULT_SHELL as a package
  // outside every bootstrap closure gets it, its function evaluated as default_shell does.
  resolved_shell project_shell();
  // DEFAULT_SHELL's DEPENDS, installed once project_shell() returns.
  std::vector<pkg *> const &project_shell_deps() const { return default_shell_deps_; }

  // The DEFAULT_SHELL key in `p`'s hash: empty when its scripts run in the platform's own.
  // A function without DEPENDS runs for it, as default_shell does. Settled by check:
  // whatever could make `p` a bootstrap package has loaded.
  std::string hashed_shell(pkg const &p);

  // The shell and key packages outside every bootstrap closure get, for an envy that `p`'s
  // scripts run: under their ENV, DEFAULT_SHELL may come out as another. nullopt if
  // unknown.
  std::optional<default_shell_decl> shell_for_children(pkg *p);

  // Whether `p`'s shell resolves now, without running a DEFAULT_SHELL function.
  bool default_shell_known(pkg const *p) const;

  // Resolves the host roots, fills in the bin dir (deploy_refresh), runs to completion.
  void run_full(std::vector<pkg_cfg const *> const &roots);

  // A weak reference `roots` reach may be answered by any manifest entry, as in a whole
  // install: the rest are loaded then. `alone` answers from `roots` instead.
  void resolve_graph(std::vector<pkg_cfg const *> const &roots, bool alone = false);

  // Keys of every root resolve_graph was given, in order: a phase's bare name re-resolves
  // exactly these, or a spec this run never loaded could fail it.
  std::vector<std::string> resolved_roots() const;

  // Completes the roots and all they depend on, not what was loaded only to answer a weak
  // reference; throws run_failures.
  void run_to_completion();

  void extend_dependencies_to_completion(pkg *p);

  std::filesystem::path const &cache_root() const;

  // Bundle registry management
  // Register a fetched bundle; returns existing if already registered
  bundle *register_bundle(std::string const &identity,
                          std::unordered_map<std::string, std::string> specs,
                          std::filesystem::path cache_path);

  bundle *find_bundle(std::string const &identity) const;

  manifest const *get_manifest() const;
  std::filesystem::path project_root() const;  // manifest's; empty without one
  void set_depot_index(package_depot_index idx);
  void set_ignore_depot(bool ignore);

  // Depot access for a cache miss, before it takes its entry's lock. Lazily starts the
  // single-step "#depot" task on first use (fetches every PACKAGE_DEPOTS manifest, running
  // FETCH functions after their DEPENDS complete) and blocks until the merged
  // index is published. Returns nullptr when no depot is configured, depot is
  // ignored, or `p` is in the depot's DEPENDS closure (depot_bootstrap —
  // bootstrap packages never consult the depot). Throws if the depot task or a
  // depot dependency failed. Mirrors default_shell()'s handshake exactly.
  package_depot_index const *depot_index_for(pkg *p);

  // Flag `p` and its dependency closure as a member of `kind`. Idempotent. Throws if any
  // member holds an unresolved weak reference or a spec's SETUP selection: no closure
  // overlaps the resolution barrier, so either would land after the phase that needed it.
  // Every newly flagged member wakes the global condition: the bit is what releases a
  // package already parked in a depot or default-shell wait.
  void mark_closure(pkg *p, pkg_closure kind, std::string reason = {});  // why p is in it

  // Carry every closure membership from a package to a dependency just wired to it.
  // Every wiring site calls this, so a new closure kind is one edit in kAllClosures.
  void propagate_closures(pkg *from, pkg *to);

  // Set before the run, never during it: resolving up front is what makes a collision
  // fail with nothing written. Null means every vendor step is a no-op.
  void set_vendor_plan(vendor_plan plan);
  // Not `vendor_plan()`: a member function of that name would change the meaning of the
  // type name used just above it, which GCC rejects outright.
  vendor_plan const *vendor() const;

  // Set before the run: an outcome that did no work (a cache hit) logs at DEBUG, work
  // at INFO. For stderr that isn't envy's narrative: a wrapped tool's, a shell prompt's.
  void set_quiet_idle_outcomes(bool quiet);
  bool quiet_idle_outcomes() const;

  // Export phase configuration — set before resolve_graph() for pipeline export
  void set_export_config(export_phase_config cfg);
  export_phase_config const *export_config() const;

  // Thread-safe export result collection (called by phase handler)
  void record_export_result(pkg_key const &key, std::string output_line);
  std::string const *get_export_result(pkg_key const &key) const;

#ifdef ENVY_UNIT_TEST
  pkg_phase get_pkg_target_phase(pkg_key const &key) const;
#endif

 private:
  // Watermark mapping: pkg_phase `p` as a "run/wait through p inclusive" bound
  // is watermark int(p)+1 (task_engine watermark N = first N steps completed).
  static constexpr int watermark_through(pkg_phase p) { return static_cast<int>(p) + 1; }

  std::unique_ptr<pkg> make_pkg(pkg_cfg const *cfg,
                                tui::section_handle section,
                                std::string canonical_identity_hash);
  task_engine::task_config make_pkg_task_config(pkg *p);
  task_engine::observer make_trace_observer();
  std::string trace_display(std::string const &key) const;
  void process_fetch_dependencies(pkg *p);

  // Every failed task's message, deduplicated and sorted: a dependent re-stores its
  // dependency's message verbatim, so the raw list repeats.
  std::vector<std::string> failure_messages() const;
  void throw_if_failed();  // run_failures, less what log_failure already printed

  // Failure hooks, on the failed task's worker. An error a task raised itself prints once,
  // unless resolve_graph is running: it throws what fails, for its caller to report.
  void log_failure(std::string const &key);
  void report_failed_pkg(pkg *p);  // and its row's last word: failed or skipped

  // Intern the packages `depends` names and flag them `kind`, without starting any.
  // `what` prefixes a query's error; `reason` is why each is in the closure.
  std::vector<pkg *> intern_closure(std::vector<std::string> const &depends,
                                    pkg_closure kind,
                                    std::string const &what,
                                    char const *reason);

  // Intern DEFAULT_SHELL.DEPENDS and flag the closure. resolve_graph calls it before
  // any worker exists, so a member's own string verbs see the carve-out without
  // racing; the #default_shell task repeats it (a no-op) and is what runs them.
  void intern_default_shell_deps();
  void intern_depot_deps();  // PACKAGE_DEPOTS' DEPENDS, once

  // Whether `p` is exempt from the manifest shell: no package at all, or one in a
  // bootstrap closure. Pure atomic reads — a wait predicate calls it.
  bool builtin_shell_only(pkg const *p) const;

  // Publish `p`'s PRODUCTS into the project-wide registry, called by p's own
  // worker the instant its spec is known. Eager (not barrier-batched) so a
  // consumer whose dependency edge forced `p` through pkg_export is guaranteed
  // to observe the entry — that edge is what makes the provider's payload
  // readable, so registry visibility must not lag behind it.
  void register_products(pkg *p);

  struct weak_pass {
    size_t resolved{ 0 };               // to a match or a fallback
    std::vector<std::string> missing;   // nothing matches, and no fallback
    std::vector<std::string> unusable;  // what matches is ambiguous, or not the one pinned
  };
  weak_pass resolve_weak_references();
  bool load_rest_of_manifest();  // once, for weak references; false: already done

  void validate_product_fallbacks();
  void validate_product_commands();
  void validate_setup_selections();
  void extend_dependencies_recursive(pkg *p, std::unordered_set<pkg_key> &visited);
  void wait_for_resolution_phase();
  void on_spec_fetch_start();
  void on_spec_fetch_complete();

  // Both bootstrap tasks publish through the same three-state handshake: the value
  // is written before the atomic flips, and waiters read it after.
  enum class task_state : int { NOT_READY, READY, FAILED };

  static constexpr char kDepotTaskKey[]{ "#depot" };
  static constexpr char kDefaultShellTaskKey[]{ "#default_shell" };

  void start_shared_task(char const *key);  // a throw would lose the once_flag's latch
  void ensure_depot_task_started();
  void run_depot_step();  // #depot step 0 (worker thread)

  void ensure_default_shell_task_started();
  void run_default_shell_step();  // #default_shell step 0 (worker thread)

  cache &cache_;
  manifest const *manifest_{ nullptr };  // For bundle fetch function lookup
  platform_target const target_;
  // This host's PACKAGES entries that select SETUP pairs: they hold however a query
  // reaches the package.
  std::vector<std::pair<pkg_key, pkg_cfg const *>> manifest_setups_;

  // DEFAULT_SHELL: the declaration is parsed at construction (so a malformed one
  // fails the run early), the function form evaluated by the #default_shell task.
  // Callers block on the global condition until READY/FAILED (or their own closure
  // membership lands). default_shell_deps_ is written once, before any worker can
  // read it; the value is written before the state flips. A failure is the task's own:
  // waiting on it throws what it, or the dependency it inherited it from, died of.
  default_shell_decl default_shell_decl_;
  std::vector<pkg *> default_shell_deps_;
  std::once_flag default_shell_task_once_;
  std::atomic<task_state> default_shell_state_{ task_state::NOT_READY };
  default_shell_decl default_shell_;  // the function's answer
  std::optional<default_shell_decl>
      adopted_shell_;  // shell_for_children of the envy above
  std::unique_ptr<pkg> default_shell_consumer_;

  // Depot state machine: importers block on the global condition until READY/
  // FAILED (or their own depot_bootstrap membership lands). depot_index_ is written
  // by the #depot worker (or set_depot_index) strictly before READY publishes.
  std::once_flag depot_task_once_;
  std::optional<package_depot_index> depot_index_;
  std::atomic<task_state> depot_state_{ task_state::NOT_READY };
  std::atomic_bool depot_pre_set_{ false };
  std::atomic_bool depot_ignored_{ false };

  // lua_index → deps for each FETCH entry: the #depot worker's own.
  std::vector<std::pair<size_t, std::vector<pkg *>>> depot_fn_deps_;

  // Domain state (mutex_ guards the maps below; never held across core_ waits)
  std::unordered_map<pkg_key, std::unique_ptr<pkg>> packages_;
  mutable std::mutex mutex_;
  std::atomic_int pending_spec_fetches_{ 0 };

  // The rest of the manifest is loaded, or is not to be. Until it is no weak reference is
  // answered: what a depot brings in is in it too, whether or not one is consulted.
  bool whole_manifest_{ false };  // resolve_graph's own

  std::vector<std::string> resolved_roots_;  // guarded by mutex_

  std::atomic_bool resolving_{ false };              // inside resolve_graph, or it threw
  std::unordered_set<std::string> logged_failures_;  // guarded by mutex_

  // Product name → its one provider on target_, or a package offering it elsewhere alone.
  struct product_provider {
    pkg *p;
    bool here;  // the entry's platforms admit target_
  };
  std::unordered_map<std::string, product_provider> product_registry_;

  // Bundle registry: maps bundle identity → bundle (populated during fetch)
  std::unordered_map<std::string, std::unique_ptr<bundle>> bundle_registry_;

  // Vendor plan (set before the run, read by the vendor phase on worker threads)
  std::optional<vendor_plan> vendor_plan_;
  bool quiet_idle_outcomes_{ false };  // set before the run, like the vendor plan

  // Export phase state (set before resolve_graph, read by phase handler)
  std::optional<export_phase_config> export_config_;
  std::unordered_map<std::string, std::string> export_results_;  // guarded by mutex_

  // Declared last: workers capture pkg*/this, so the core (which joins them)
  // must be destroyed before the maps above.
  task_engine core_;
};

// engine::default_shell for `p`, or the platform built-in when `p` has no engine
// (unit-test packages). Phase code reaches the manifest shell through here.
resolved_shell pkg_default_shell(pkg *p);

// `p`'s shell if it resolves now (see default_shell_known), else nullopt.
std::optional<resolved_shell> pkg_known_shell(pkg *p);

// A platform whose PACKAGES entries are neither this host's nor those of one listed
// before.
struct foreign_platform {
  platform_target on;
  std::vector<pkg_cfg const *> roots;
};
std::vector<foreign_platform> engine_foreign_platforms(manifest const &m);

// Calls `visit` with each one's graph, as far as this host can tell; installs only what a
// spec fetch needs. False if a spec would not load, so products may be missing; no throw.
bool engine_visit_foreign(cache &c,
                          manifest const &m,
                          std::vector<foreign_platform> const &platforms,
                          bool ignore_depot,
                          function_ref<void(engine &)> visit);

// Filter pkg_cfgs to those matching the current host platform.
// Packages with empty platforms match all hosts.
std::vector<pkg_cfg const *> engine_filter_host_platform(
    std::vector<pkg_cfg const *> const &cfgs);

// This host's entries of `packages`: those `queries` name, each exactly one, or all of
// them without any. Throws for a query that names none here; cmd_name prefixes it.
std::vector<pkg_cfg const *> engine_resolve_targets(
    std::vector<pkg_cfg *> const &packages,
    std::vector<std::string> const &queries,
    std::string const &cmd_name);

}  // namespace envy
