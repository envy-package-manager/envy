#include "cmd_bin.h"

#include "activation.h"
#include "blake3_util.h"
#include "cache.h"
#include "cli.h"
#include "cmd_install.h"
#include "deploy.h"
#include "engine.h"
#include "env_ops.h"
#include "manifest.h"
#include "phases/phase_check.h"
#include "pkg.h"
#include "pkg_cfg.h"
#include "pkg_env.h"
#include "pkg_key.h"
#include "pkg_phase.h"
#include "platform.h"
#include "product_expand.h"
#include "product_run.h"
#include "product_util.h"
#include "reexec.h"
#include "run_chain.h"
#include "shell.h"
#include "tui.h"
#include "util.h"

#include "cli_parse.h"
#include "picojson.h"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace envy {

cli_cmd &cmd_bin::register_cli(cli_cmd &app, cfg &c) {
  auto &sub{ app.sub("bin",
                     "Run a bin-dir name: its COMMANDS entry, else the product, in the "
                     "project's activation") };
  sub.pos("name", c.name, "Command or product name").required();
  sub.pos("args", c.args, "Its arguments, after '--'");
  sub.opt("--manifest", c.manifest_path, "Path to envy.lua manifest");
  auto const product{
    sub.flag("--product", c.product, "Run the product, never a command")
  };
  sub.flag("--command", c.command, "Run the command, never a product").excludes(product);
  return sub;
}

cmd_bin::cmd_bin(cfg cfg, std::optional<std::filesystem::path> const &cli_cache_root)
    : cfg_{ std::move(cfg) }, cli_cache_root_{ cli_cache_root } {}

namespace {

// The phase whose PATH found this project's script (kEnvPhase, from pkg_env_for_phase).
struct calling_phase {
  std::filesystem::path manifest;
  std::string pkg;
  pkg_phase phase;
  std::filesystem::path root;
  std::vector<std::string> roots;  // what its command resolved: the same weak providers
  std::string hash;                // pkg_cache_hash of `pkg` there
};

// None under `--manifest`, or unless kEnvPhase names this script's bin dir: another run's.
std::optional<calling_phase> calling_phase_of(cmd_bin::cfg const &cfg,
                                              shell_env_t const &live) {
  std::string const *const raw{ env_get(live, kEnvPhase) };
  if (!raw || !cfg.project_dir || cfg.manifest_path) { return std::nullopt; }
  auto const parsed{ run_chain_parse(*raw) };
  if (!parsed || !parsed->is<picojson::object>()) { return std::nullopt; }
  picojson::value const &at{ *parsed };
  auto const text{ [&](char const *key) {
    auto const &v{ at.get(key) };
    return v.is<std::string>() ? v.get<std::string>() : std::string{};
  } };
  std::filesystem::path const bin{ util_path_from_utf8(text("bin")) };
  std::error_code ec;
  if (bin.empty() || !std::filesystem::equivalent(bin, *cfg.project_dir, ec)) {
    return std::nullopt;
  }
  auto const phase{ pkg_phase_parse(text("phase")) };
  if (!phase || !at.get("roots").is<picojson::array>()) {
    throw_runtime_error({ "bin: unreadable ", kEnvPhase, ": ", *raw });
  }
  std::vector<std::string> roots;
  for (auto const &r : at.get("roots").get<picojson::array>()) {
    roots.push_back(r.to_str());
  }
  return calling_phase{ .manifest = util_path_from_utf8(text("manifest")),
                        .pkg = text("pkg"),
                        .phase = *phase,
                        .root = util_path_from_utf8(text("root")),
                        .roots = std::move(roots),
                        .hash = text("hash") };
}

// `name` as if envy had written no script for it: what the caller's PATH holds past
// envy's.
std::string host_program(std::string const &name,
                         shell_env_t const &live,
                         std::string_view otherwise) {
  std::string const *const path{ env_get(live, "PATH") };
  std::error_code ec;
  auto const cwd{ std::filesystem::current_path(ec) };
  auto found{ product_util_find_program(name, { name }, cwd, path ? *path : "", cwd) };
  if (!found) {
    throw_runtime_error({ "bin: '", name, "' not found on PATH", otherwise });
  }
  return std::move(*found);
}

// The tool as that phase runs it, in the caller's env and cwd; nothing installs, so a
// package mid-build runs its own products without re-entering its lock. A name the phase
// may not run is the host's tool -- unless `product_only`: asked for the product, it
// fails.
tool_plan plan_phase_tool(engine &eng,
                          manifest const &m,
                          calling_phase const &at,
                          std::string const &name,
                          bool product_only,
                          shell_env_t live) {
  pkg *const p{ eng.find_exact(pkg_key{ at.pkg }) };
  if (!p || pkg_cache_hash(*p) != at.hash) {
    throw_runtime_error(
        { "bin: ", at.manifest, " no longer resolves '", at.pkg, "' as its build did" });
  }
  std::string const path{ [&] {
    std::string const *const v{ env_get(live, "PATH") };
    return v ? *v : std::string{};
  }() };
  std::error_code ec;
  auto const cwd{ std::filesystem::current_path(ec) };
  char const *const command{ m.find_command(name)
                                 ? "; it is a COMMANDS entry, which a phase never runs"
                                 : "" };
  auto argv{ [&] {
    if (auto own{ product_phase_argv(p, at.phase, name, at.root, path, cwd) }) {
      return std::move(*own);
    }
    if (product_only) {  // asked for the product: never the host's tool of its name
      throw_runtime_error({ "bin: the ",
                            pkg_phase_name(at.phase),
                            " phase of ",
                            at.pkg,
                            " may not run product '",
                            name,
                            "': it runs its dependencies' products, and its own once "
                            "installed" });
    }
    return std::vector<std::string>{ host_program(name, live, command) };
  }() };
  if (!util_path_from_utf8(argv.front()).has_parent_path()) {  // bare: this script again
    throw_runtime_error({ "bin: '", argv.front(), "' not found on PATH", command });
  }
  return { .argv = std::move(argv), .live = live, .to = std::move(live) };
}

// Whether a SETUP pair of `p`, whose payload is in place, started this process.
bool setup_pair_above(pkg &p) {
  return std::ranges::any_of(p.setup_pairs, [&](auto const &pair) {
           return pkg_runs_above(&p, pair.first);
         }) &&
         (p.type == pkg_type::USER_MANAGED ||
          cache::is_entry_complete(pkg_predicted_path(&p).parent_path()));
}

// `envy install [query...]` as typed here, env defaults and all, anchored where this run
// is: what a command's `install` runs first.
cmd_install::cfg install_cfg_of(cmd_bin::cfg const &cfg,
                                std::vector<std::string> queries) {
  std::string a0{ "envy" }, a1{ "install" };
  char *argv[]{ a0.data(), a1.data(), nullptr };
  auto parsed{ cli_parse(2, argv) };
  if (!parsed.cmd_cfg) {  // an env default `envy install` would refuse too
    throw_runtime_error(
        { "COMMANDS[\"", cfg.name, "\"]: cannot install before it: ", parsed.cli_output });
  }
  auto install{ std::get<cmd_install::cfg>(std::move(*parsed.cmd_cfg)) };
  install.queries = std::move(queries);
  return install;
}

// What an install pass's marker answers to: every manifest file the load ran, and the
// cache it installed into. A tool that outlives an edit -- a shell or an IDE a command
// started -- or that points at another cache installs again.
std::string marker_digest(manifest const &m, cache const &c) {
  std::string const inputs{ m.inputs_digest + '\0' + run_chain_key(c.root()) };
  auto const digest{ blake3_hash(inputs.data(), inputs.size()) };
  return util_bytes_to_hex(digest.data(), 8);
}

// The env value `name` holds in `env`; empty when absent.
std::string env_text(shell_env_t const &env, char const *name) {
  std::string const *const v{ env_get(env, name) };
  return v ? *v : std::string{};
}

// What a command's install pass covers on this host: the marker it records, and the
// packages whose ENV its tool gets. nullopt: its closure alone. A query whose package is
// not for this host drops out quietly, so one list serves every OS; none left, no pass.
struct install_scope {
  run_marker marker;
  std::vector<pkg_cfg const *> targets;
};

std::optional<install_scope> install_scope_of(project_command const &c,
                                              manifest const &m) {
  return envy::visit(
      match{ [](std::monostate) -> std::optional<install_scope> { return std::nullopt; },
             [&](project_command::install_all) -> std::optional<install_scope> {
               return install_scope{ .marker = { .all = true, .queries = {} },
                                     .targets = engine_filter_host_platform(
                                         { m.packages.begin(), m.packages.end() }) };
             },
             [&](std::vector<std::string> const &queries) -> std::optional<install_scope> {
               install_scope r;
               for (auto const &q : queries) {
                 if (auto const *const target{
                         manifest_match_query(m.packages,
                                              q,
                                              "COMMANDS[\"" + c.name + "\"]",
                                              platform::host()) }) {
                   r.marker.queries.push_back(q);
                   r.targets.push_back(target);
                 }
               }
               return r.targets.empty() ? std::nullopt : std::optional{ std::move(r) };
             } },
      c.install);
}

// A COMMANDS entry as `envy bin` execs it: rendered against the host graph `eng` resolved,
// each product it names installed with its closure, in the project's activation -- with
// the ENV of what it names and of its shell's DEPENDS (a throwing one fatal), and of what
// its install pass, `scope`, covered.
tool_plan plan_command(engine &eng,
                       manifest const &m,
                       project_command const &c,
                       std::vector<pkg_cfg const *> const &scope,
                       std::vector<std::string> const &args,
                       shell_env_t live) {
  std::string const what{ "COMMANDS[\"" + c.name + "\"]" };
  auto const anchor{ activation_anchor_read(eng.cache_root(), m.manifest_path) };
  auto const *const script{ std::get_if<std::string>(&c.run) };
  std::vector<std::string> const fn_argv{
    std::holds_alternative<project_command::function>(c.run)
        ? m.call_command_fn(c.name, args)
        : std::vector<std::string>{}
  };

  // Each product it names, installed with its closure in parallel: their ENV is the
  // tool's.
  std::vector<pkg *> strict;
  auto const add{ [&](pkg *q) {
    if (q && std::ranges::find(strict, q) == strict.end()) { strict.push_back(q); }
  } };
  for (auto const &text : project_command_texts(c, fn_argv)) {
    for (auto const &h : product_util_placeholders(text)) {
      if (h.escape()) { continue; }
      pkg *const q{ eng.find_product_provider(h.name) };
      if (!q) {
        throw_runtime_error({ what,
                              std::holds_alternative<project_command::product>(c.run)
                                  ? std::string{ " has no run, and" }
                                  : " runs '{{" + h.name + "}}', but",
                              " no package on this host provides '",
                              h.name,
                              "'" });
      }
      add(q);
    }
  }
  product_run_install(eng, strict);
  // A script's shell, before the activation: it installs DEPENDS, whose ENV it may need.
  std::optional<resolved_shell> shell;
  if (script) {
    shell = eng.project_shell();
    for (pkg *dep : eng.project_shell_deps()) { add(dep); }
  }
  std::vector<pkg *> covered;  // what its install pass covered: ENV, best-effort
  for (auto const *cfg : scope) {
    if (pkg *const q{ eng.find_exact(pkg_key{ *cfg }) }) { covered.push_back(q); }
  }

  shell_env_t to{ activation_for_tool(eng, m, anchor, live, strict, covered) };
  auto const owner{ [&](std::string const &name) {
    return eng.find_product_provider(name);
  } };
  auto const installed{ [](pkg *q) { return q->pkg_path; } };
  product_render const render{ .pkg_path = installed, .state_root = anchor.root };
  for (auto const &[name, value] : c.env) {
    env_put(to,
            name,
            product_util_render_text(value, owner, render, what + ".env." + name));
  }
  if (c.cwd) {  // before a bare program is searched for: relative PATH entries are its
    std::error_code ec;
    std::filesystem::path const dir{ anchor.root / util_path_from_utf8(*c.cwd) };
    std::filesystem::current_path(dir, ec);
    if (ec) {
      throw_runtime_error({ what, ".cwd: cannot enter ", dir, ": ", ec.message() });
    }
  }

  std::vector<std::string> argv;
  if (script) {
    auto const cwd{ std::filesystem::current_path() };
    std::string const expanded{ product_expand(*script,
                                               { .p = nullptr,
                                                 .phase = pkg_phase::none,
                                                 .what = what,
                                                 .shell = *shell,
                                                 .env = to,
                                                 .cwd = cwd,
                                                 .state_root = anchor.root,
                                                 .held = nullptr,
                                                 .project = owner,
                                                 .project_command = c.name }) };
    auto command{
      shell_command_for(*shell, expanded, c.name, args, eng.cache_root() / "commands", to)
    };
    for (auto &[k, v] : command.env) { env_put(to, k, std::move(v)); }
    argv = std::move(command.argv);
  } else {
    std::string program;
    argv = product_util_render_elements(project_command_argv(c, fn_argv),
                                        owner,
                                        render,
                                        what,
                                        &program);
    argv.front() = product_run_program(argv.front(),
                                       { program, c.name },
                                       what,
                                       anchor,
                                       env_get(to, "PATH"));
    argv.insert(argv.end(), args.begin(), args.end());
  }
  return { .argv = std::move(argv), .live = std::move(live), .to = std::move(to) };
}

// A bin-dir name: its COMMANDS entry -- nothing at all off its platforms -- unless that
// one runs above this call, then its product; else the product. --product skips COMMANDS;
// --command fails where the unqualified name would run a product. A command's `install`
// goes first, once per call chain while the manifest is unchanged. Under a phase, that
// phase's roots and its products alone: commands never reach a cache entry. Under a spec
// fetch, or the Lua of its own load (kEnvRunHost), no graph can say: the host's tool runs.
std::optional<exec_request> plan_run(
    cmd_bin::cfg const &cfg,
    std::optional<std::filesystem::path> const &cli_cache_root) {
  shell_env_t live{ shell_getenv() };
  auto const at{ calling_phase_of(cfg, live) };
  auto const found{ manifest::find_and_discover(
      at ? std::optional{ at->manifest } : cfg.manifest_path,
      false,
      cfg.project_dir) };
  std::vector<std::string> args;
  for (auto const &arg : cfg.args) {  // main's argv is the native encoding
    args.push_back(util_path_to_utf8(std::filesystem::path{ arg }));
  }
  std::string const &name{ cfg.name };
  std::string const key{ run_chain_key(found.path) };

  std::string const host_above{ env_text(live, kEnvRunHost) };
  if (!at && (run_chain_running(host_above, key, name) ||
              run_chain_running(host_above, key, kRunChainAny))) {
    std::string const why{ "the project's '" + name +
                           "' cannot run until what started this call is done" };
    if (cfg.product || cfg.command) { throw_runtime_error({ "bin: ", why }); }
    std::vector<std::string> argv{ host_program(name, live, ", and " + why) };
    tui::warn("bin: running %s: %s", argv.front().c_str(), why.c_str());
    argv.insert(argv.end(), args.begin(), args.end());
    return exec_request{ .argv = std::move(argv), .from = live, .to = live };
  }
  // Until the tool execs: Lua run to load, resolve or plan it may ask for `name`.
  std::optional<env_children_scope> starting{
    std::in_place,
    kEnvRunHost,
    run_chain_with_running(host_above, key, name)
  };
  auto const [m, c]{ cmd_startup_load(
      "bin",
      found,
      cmd_resolve("bin", found, cli_cache_root, cmd_load::MUTATE),
      cmd_load::MUTATE) };

  std::string const digest{ marker_digest(*m, *c) };
  std::string const installed_above{ env_text(live, kEnvRunInstalled) };
  std::string const running_above{ env_text(live, kEnvRunCommands) };
  project_command const *const declared{ at || cfg.product ? nullptr
                                                           : m->find_command(name) };
  bool const nested{ declared && run_chain_running(running_above, key, name) };
  std::string const above{ "COMMANDS[\"" + name + "\"] already runs above this call" };
  if (cfg.command) {  // asked for the command: wherever the name means a product, fail
    if (at) { throw_runtime_error({ "bin: a phase runs products, never COMMANDS" }); }
    if (!declared) {
      throw_runtime_error({ "bin: ", m->manifest_path, ": COMMANDS has no '", name, "'" });
    }
    if (nested) { throw_runtime_error({ "bin: ", above }); }
  }
  project_command const *const command{ nested ? nullptr : declared };
  if (command && !util_platform_matches(command->platforms,
                                        platform::os_name(),
                                        platform::arch_name())) {
    // Over a product of its name too: `clang-format` skipped on Windows stays skipped.
    tui::debug("COMMANDS[\"%s\"] is not for %.*s; nothing runs",
               name.c_str(),
               static_cast<int>(platform::os_name().size()),
               platform::os_name().data());
    return std::nullopt;
  }

  if (command) {  // its product may still run: `name` below it is that one
    starting.emplace(kEnvRunCommands, run_chain_with_running(running_above, key, name));
  }

  auto marker{ run_chain_installed(installed_above, key, digest) };
  auto const scope{ command ? install_scope_of(*command, *m) : std::nullopt };
  if (command) {
    // Not under an install of this manifest: a SETUP pair of that install may be our
    // caller.
    if (scope && !run_marker_covers(marker, scope->marker) &&
        install_project(install_cfg_of(cfg, scope->marker.queries), *m, *c, true)) {
      marker = run_marker_merged(marker, scope->marker);
    }
  }

  engine eng{ *c, m.get() };
  eng.set_quiet_idle_outcomes(true);  // a cache hit is no news on the tool's stderr
  auto plan{ [&] {
    if (at) {
      auto const entries{ engine_filter_host_platform(
          { m->packages.begin(), m->packages.end() }) };
      std::vector<pkg_cfg const *> roots;  // in the build's order: the same fallbacks win
      for (auto const &root : at->roots) {
        auto const it{ std::ranges::find_if(entries, [&](auto const *cfg_entry) {
          return pkg_key{ *cfg_entry }.canonical() == root;
        }) };
        if (it != entries.end()) { roots.push_back(*it); }
      }
      eng.resolve_graph(roots);
      return plan_phase_tool(eng, *m, *at, name, cfg.product, std::move(live));
    }
    eng.resolve_graph(
        engine_filter_host_platform({ m->packages.begin(), m->packages.end() }));
    deploy_refresh(eng);
    if (command) {
      return plan_command(eng,
                          *m,
                          *command,
                          scope ? scope->targets : std::vector<pkg_cfg const *>{},
                          args,
                          std::move(live));
    }
    pkg *const provider{ eng.find_product_provider(name) };
    if (!provider) {
      if (!nested && !cfg.product) {
        throw_runtime_error(
            { "bin: '", name, "' is neither a command nor a product on this host" });
      }
      throw_runtime_error({ "bin: ",
                            nested ? above + ", and " : std::string{},
                            "no package on this host provides '",
                            name,
                            "'",
                            cfg.product ? product_run_command_hint(*m, name) : "" });
    }
    // Below its own SETUP pair it is installed, and runs without those pairs again.
    if (!setup_pair_above(*provider)) { product_run_install(eng, { provider }); }
    return product_run_plan(eng, *m, provider, name, "bin");
  }() };
  if (!command) { plan.argv.insert(plan.argv.end(), args.begin(), args.end()); }
  if (!at) {
    if (marker) {
      env_put(plan.to,
              kEnvRunInstalled,
              run_chain_with_installed(installed_above, key, digest, *marker));
    }
    if (command) {
      env_put(plan.to, kEnvRunCommands, run_chain_with_running(running_above, key, name));
    } else if (!running_above.empty()) {
      env_put(plan.to, kEnvRunCommands, running_above);
    }
  }
  return exec_request{ .argv = std::move(plan.argv),
                       .from = std::move(plan.live),
                       .to = std::move(plan.to) };
}

}  // namespace

// The tool owns stdout: anything envy or a spec's Lua prints meanwhile goes to stderr.
// main runs the request once the tui is down; with none, there is nothing to run.
void cmd_bin::execute() {
  auto request{ [&] {
    stdout_to_stderr redirect;
    try {
      auto r{ plan_run(cfg_, cli_cache_root_) };
      tui::flush();  // queued lines land while stderr stands in for stdout
      redirect.restore();
      return r;
    } catch (reexec_request const &) {
      redirect.restore();  // the pinned envy prints the tool's stdout itself
      throw;
    }
  }() };
  if (request) { throw std::move(*request); }
}

}  // namespace envy
