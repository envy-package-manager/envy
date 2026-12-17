#include "cmd_bin.h"

#include "activation.h"
#include "blake3_util.h"
#include "cli.h"
#include "cmd_install.h"
#include "deploy.h"
#include "engine.h"
#include "env_ops.h"
#include "manifest.h"
#include "phases/phase_check.h"
#include "pkg.h"
#include "pkg_cfg.h"
#include "pkg_key.h"
#include "pkg_phase.h"
#include "platform.h"
#include "product_expand.h"
#include "product_run.h"
#include "product_util.h"
#include "reexec.h"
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
  std::filesystem::path bin;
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
  picojson::value at;
  if (!picojson::parse(at, *raw).empty() || !at.is<picojson::object>()) {
    return std::nullopt;
  }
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
    throw_runtime_error({ "product: unreadable ", kEnvPhase, ": ", *raw });
  }
  std::vector<std::string> roots;
  for (auto const &r : at.get("roots").get<picojson::array>()) {
    roots.push_back(r.to_str());
  }
  return calling_phase{ .bin = bin,
                        .manifest = util_path_from_utf8(text("manifest")),
                        .pkg = text("pkg"),
                        .phase = *phase,
                        .root = util_path_from_utf8(text("root")),
                        .roots = std::move(roots),
                        .hash = text("hash") };
}

// The tool as that phase runs it, in the caller's env and cwd; nothing installs, so a
// package mid-build runs its own products without re-entering its lock. A name the phase
// may not run is whatever PATH holds past the bin dir, as if the script weren't there.
tool_plan plan_phase_tool(engine &eng,
                          calling_phase const &at,
                          std::string const &name,
                          shell_env_t live) {
  pkg *const p{ eng.find_exact(pkg_key{ at.pkg }) };
  if (!p || pkg_cache_hash(*p) != at.hash) {
    throw_runtime_error({ "product: ",
                          at.manifest,
                          " no longer resolves '",
                          at.pkg,
                          "' as its build did" });
  }
  std::string const path{ [&] {
    std::string const *const v{ env_get(live, "PATH") };
    return v ? *v : std::string{};
  }() };
  std::error_code ec;
  auto const cwd{ std::filesystem::current_path(ec) };
  auto argv{ [&] {
    if (auto own{ product_phase_argv(p, at.phase, name, at.root, path, cwd) }) {
      return std::move(*own);
    }
    auto found{ product_util_find_program(name, name, path, cwd, &at.bin) };
    return std::vector<std::string>{ found ? std::move(*found) : name };
  }() };
  if (!util_path_from_utf8(argv.front()).has_parent_path()) {  // bare: this script again
    throw_runtime_error({ "product: '", argv.front(), "' not found on PATH" });
  }
  return { .argv = std::move(argv), .live = live, .to = std::move(live) };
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
  install.project_dir = cfg.project_dir;
  install.manifest_path = cfg.manifest_path;
  install.queries = std::move(queries);
  return install;
}

// What an install pass covered: all of `envy install`, or these queries.
struct run_marker {
  bool all{ false };
  std::vector<std::string> queries;
};

// The manifest's bytes, digested: a tool that outlives an edit -- a shell or an IDE a
// command started -- installs again.
std::string manifest_digest(manifest const &m) {
  auto const bytes{ util_read_file_or_empty(m.manifest_path) };
  auto const digest{ blake3_hash(bytes.data(), bytes.size()) };
  return util_bytes_to_hex(digest.data(), 8);
}

// kEnvRunInstalled as `live` carries it for `m` unchanged; nullopt if absent, another
// manifest's, or from bytes since edited.
std::optional<run_marker> inherited_marker(shell_env_t const &live, manifest const &m) {
  std::string const *const raw{ env_get(live, kEnvRunInstalled) };
  picojson::value v;
  if (!raw || !picojson::parse(v, *raw).empty() || !v.is<picojson::object>() ||
      !v.get("manifest").is<std::string>() || !v.get("digest").is<std::string>()) {
    return std::nullopt;
  }
  std::error_code ec;
  if (v.get("digest").get<std::string>() != manifest_digest(m) ||
      !std::filesystem::equivalent(
          util_path_from_utf8(v.get("manifest").get<std::string>()),
          m.manifest_path,
          ec)) {
    return std::nullopt;
  }
  run_marker r{ .all = v.get("installed").is<bool>() && v.get("installed").get<bool>(),
                .queries = {} };
  if (v.get("installed").is<picojson::array>()) {
    for (auto const &q : v.get("installed").get<picojson::array>()) {
      if (q.is<std::string>()) { r.queries.push_back(q.get<std::string>()); }
    }
  }
  return r;
}

std::string marker_json(manifest const &m, run_marker const &r) {
  picojson::object o;
  o["manifest"] = picojson::value{ util_path_to_utf8(m.manifest_path) };
  o["digest"] = picojson::value{ manifest_digest(m) };
  if (r.all) {
    o["installed"] = picojson::value{ true };
  } else {
    picojson::array qs;
    for (auto const &q : r.queries) { qs.emplace_back(q); }
    o["installed"] = picojson::value{ std::move(qs) };
  }
  return picojson::value{ std::move(o) }.serialize();
}

// What `c` installs first on this host; nullopt: its closure alone. A query whose package
// is not for this host drops out quietly, so one list serves every OS; none left, no pass.
std::optional<run_marker> install_scope(project_command const &c, manifest const &m) {
  return envy::visit(
      match{ [](std::monostate) -> std::optional<run_marker> { return std::nullopt; },
             [](project_command::install_all) -> std::optional<run_marker> {
               return run_marker{ .all = true, .queries = {} };
             },
             [&](std::vector<std::string> const &queries) -> std::optional<run_marker> {
               run_marker r;
               for (auto const &q : queries) {
                 auto const *const target{
                   manifest_match_query(m.packages, q, "COMMANDS[\"" + c.name + "\"]")
                 };
                 if (util_platform_matches(target->platforms,
                                           platform::os_name(),
                                           platform::arch_name())) {
                   r.queries.push_back(q);
                 }
               }
               return r.queries.empty() ? std::nullopt : std::optional{ std::move(r) };
             } },
      c.install);
}

bool covers(std::optional<run_marker> const &have, run_marker const &want) {
  return have &&
         (have->all || (!want.all && std::ranges::all_of(want.queries, [&](auto &q) {
            return std::ranges::find(have->queries, q) != have->queries.end();
          })));
}

run_marker merged(std::optional<run_marker> have, run_marker const &want) {
  if (!have) { return want; }
  have->all = have->all || want.all;
  for (auto const &q : want.queries) {
    if (std::ranges::find(have->queries, q) == have->queries.end()) {
      have->queries.push_back(q);
    }
  }
  return *have;
}

// kEnvRunCommands: { "<manifest>": ["name", ...] } -- the COMMANDS names running above.
picojson::object running_commands(shell_env_t const &live) {
  std::string const *const raw{ env_get(live, kEnvRunCommands) };
  picojson::value v;
  if (!raw || !picojson::parse(v, *raw).empty() || !v.is<picojson::object>()) {
    return {};
  }
  return v.get<picojson::object>();
}

bool is_running(picojson::object const &running,
                manifest const &m,
                std::string const &name) {
  for (auto const &[path, names] : running) {
    std::error_code ec;
    if (!names.is<picojson::array>() ||
        !std::filesystem::equivalent(util_path_from_utf8(path), m.manifest_path, ec)) {
      continue;
    }
    for (auto const &n : names.get<picojson::array>()) {
      if (n.is<std::string>() && n.get<std::string>() == name) { return true; }
    }
  }
  return false;
}

// A COMMANDS entry as `envy bin` execs it: rendered against the host graph `eng` resolved,
// each product it names installed with its closure, in the project's activation.
tool_plan plan_command(engine &eng,
                       manifest const &m,
                       project_command const &c,
                       std::vector<std::string> const &args,
                       shell_env_t live) {
  std::string const what{ "COMMANDS[\"" + c.name + "\"]" };
  auto const anchor{ activation_anchor_read(eng.cache_root(), m.manifest_path) };

  // What it runs, placeholders intact: an argv, or a script for the manifest's shell.
  std::vector<std::string> elements;
  std::optional<std::string> script;
  envy::visit(
      match{
          [&](project_command::product) { elements = { "{{" + c.name + "}}" }; },
          [&](std::vector<std::string> const &argv) { elements = argv; },
          [&](project_command::function) { elements = m.call_command_fn(c.name, args); },
          [&](std::string const &s) { script = s; } },
      c.run);

  // Each product it names, installed with its closure: their ENV is the tool's.
  std::vector<pkg *> providers;
  auto const need{ [&](std::string const &text) {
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
      if (std::ranges::find(providers, q) == providers.end()) {
        providers.push_back(product_run_install(eng, q));
      }
    }
  } };
  for (auto const &e : elements) { need(e); }
  if (script) { need(*script); }
  for (auto const &[_, value] : c.env) { need(value); }

  shell_env_t to{ activation_for_tool(eng, m, anchor, live, providers) };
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
    resolved_shell const shell{ eng.project_shell() };
    auto const cwd{ std::filesystem::current_path() };
    std::string const expanded{ product_expand(
        *script,
        { .p = nullptr,
          .phase = pkg_phase::none,
          .what = what,
          .shell = shell,
          .env = to,
          .cwd = cwd,
          .state_root = anchor.root,
          .held = nullptr,
          .project = owner,
          .project_bin = product_run_bin_dir(anchor, m.meta) }) };
    auto command{
      shell_command_for(shell, expanded, c.name, args, eng.cache_root() / "commands")
    };
    for (auto &[k, v] : command.env) { env_put(to, k, std::move(v)); }
    argv = std::move(command.argv);
  } else {
    std::string program;
    argv = product_util_render_elements(elements, owner, render, what, &program);
    argv.front() = product_run_program(argv.front(),
                                       program.empty() ? c.name : program,
                                       anchor,
                                       m.meta,
                                       env_get(to, "PATH"));
    argv.insert(argv.end(), args.begin(), args.end());
  }
  return { .argv = std::move(argv), .live = std::move(live), .to = std::move(to) };
}

// A bin-dir name: its COMMANDS entry -- nothing at all off its platforms -- unless that
// one runs above this call, then its product; else the product. --product skips COMMANDS;
// --command fails where the unqualified name would run a product. A command's `install`
// goes first, once per call chain while the manifest is unchanged. Under a phase, that
// phase's roots and its products alone: commands never reach a cache entry.
std::optional<exec_request> plan_run(
    cmd_bin::cfg const &cfg,
    std::optional<std::filesystem::path> const &cli_cache_root) {
  shell_env_t live{ shell_getenv() };
  auto const at{ calling_phase_of(cfg, live) };
  auto const manifest_path{ at ? std::optional{ at->manifest } : cfg.manifest_path };
  auto const [m, c]{ cmd_startup_load("bin",
                                      manifest_path,
                                      cli_cache_root,
                                      false,
                                      cfg.project_dir,
                                      cmd_load::MUTATE) };
  std::vector<std::string> args;
  for (auto const &arg : cfg.args) {  // main's argv is the native encoding
    args.push_back(util_path_to_utf8(std::filesystem::path{ arg }));
  }
  std::string const &name{ cfg.name };

  auto running{ running_commands(live) };
  project_command const *const declared{ at || cfg.product ? nullptr
                                                           : m->find_command(name) };
  bool const nested{ declared && is_running(running, *m, name) };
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

  auto marker{ inherited_marker(live, *m) };
  if (command) {
    // Not while another install of it runs: a phase of that install may be our caller.
    if (auto const want{ install_scope(*command, *m) };
        want && !covers(marker, *want) &&
        install_project(install_cfg_of(cfg, want->queries), *m, *c, true)) {
      marker = merged(marker, *want);
    }
  }

  engine eng{ *c, m.get() };
  eng.set_quiet_idle_outcomes(true);  // a cache hit is no news on the tool's stderr
  auto plan{ [&] {
    if (at) {
      std::vector<pkg_cfg const *> roots;
      for (auto const *cfg_entry : m->packages) {
        if (std::ranges::find(at->roots, pkg_key{ *cfg_entry }.canonical()) !=
            at->roots.end()) {
          roots.push_back(cfg_entry);
        }
      }
      eng.resolve_graph(roots);
      return plan_phase_tool(eng, *at, name, std::move(live));
    }
    eng.resolve_graph(
        engine_filter_host_platform({ m->packages.begin(), m->packages.end() }));
    deploy_refresh(eng);
    if (command) { return plan_command(eng, *m, *command, args, std::move(live)); }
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
                            "'" });
    }
    return product_run_plan(eng, *m, product_run_install(eng, provider), name);
  }() };
  if (!command) { plan.argv.insert(plan.argv.end(), args.begin(), args.end()); }
  if (!at) {
    if (marker) { env_put(plan.to, kEnvRunInstalled, marker_json(*m, *marker)); }
    if (command) {
      picojson::array &names{ [&]() -> picojson::array & {
        auto &v{ running[util_path_to_utf8(m->manifest_path)] };
        if (!v.is<picojson::array>()) { v = picojson::value{ picojson::array{} }; }
        return v.get<picojson::array>();
      }() };
      names.emplace_back(name);
    }
    if (!running.empty()) {
      env_put(plan.to, kEnvRunCommands, picojson::value{ running }.serialize());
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
