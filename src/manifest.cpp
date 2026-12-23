#include "manifest.h"

#include "bundle.h"
#include "engine.h"
#include "env_ops.h"
#include "envy_release.h"
#include "lua_ctx/lua_envy_loadenv_bundle.h"
#include "lua_ctx/lua_envy_subproject.h"
#include "lua_envy.h"
#include "lua_shell.h"
#include "pkg_key.h"
#include "platform.h"
#include "product_util.h"
#include "shell.h"
#include "sol_util.h"
#include "trace.h"
#include "tui.h"
#include "util.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string_view>

namespace envy {

namespace {

size_t skip_whitespace(std::string_view s, size_t pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) { ++pos; }
  return pos;
}

std::optional<bool> parse_bool_value(std::string_view value) {
  if (value == "true") { return true; }
  if (value == "false") { return false; }
  return std::nullopt;
}

bool is_key_byte(char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
}

// One directive's contents, plus where its value's bytes sit within the line. The
// offsets exist so a rewriter can splice a new value in without re-deriving the grammar.
struct directive_line {
  std::string_view key;
  std::string_view value;
  size_t value_begin{};  // first byte inside the opening quote
  size_t value_end{};    // the closing quote
};

// The one form every reader parses: `--`, blanks, `@envy`, blanks, key, blanks, "value";
// no escapes, trailing bytes ignored. nullopt for other lines; other `@envy` forms throw.
std::optional<directive_line> parse_directive_line(std::string_view line) {
  size_t pos{ skip_whitespace(line, 0) };
  if (line.substr(pos, 2) != "--") { return std::nullopt; }
  size_t const tag{ skip_whitespace(line, pos + 2) };
  if (line.substr(tag, 5) != "@envy") { return std::nullopt; }

  auto const bad{ [line](char const *why) {
    throw_runtime_error({ "malformed '@envy' directive (",
                          why,
                          "): '",
                          line.substr(0, line.find_last_not_of(" \t\r") + 1),
                          "'; the form is: -- @envy <key> \"<value>\"" });
  } };

  if (tag == pos + 2) { bad("no blank after '--'"); }
  pos = skip_whitespace(line, tag + 5);
  if (pos == tag + 5) { bad("no blank after '@envy'"); }

  size_t const key_begin{ pos };
  while (pos < line.size() && is_key_byte(line[pos])) { ++pos; }
  size_t const key_end{ pos };
  pos = skip_whitespace(line, pos);
  if (key_end == key_begin || pos == key_end || pos >= line.size() || line[pos] != '"') {
    bad("a key of [a-z0-9-], a blank, then a quoted value");
  }

  size_t const value_begin{ pos + 1 };
  size_t const value_end{ line.find('"', value_begin) };
  if (value_end == std::string_view::npos) { bad("no closing quote"); }
  auto const value{ line.substr(value_begin, value_end - value_begin) };
  if (char const *why{ envy_directive_value_problem(value) }) { bad(why); }

  return directive_line{ line.substr(key_begin, key_end - key_begin),
                         value,
                         value_begin,
                         value_end };
}

// The one walk over a manifest's '@envy' header. Reading and rewriting both go through it,
// so a rewriter cannot edit a line the parser does not read.
template <typename fn>
void scan_envy_header(std::string_view content, fn const &on_directive) {
  std::vector<std::string_view> seen;  // a repeat would need a rule every reader shares
  for (size_t line_start{ 0 }; line_start < content.size();) {
    size_t const nl{ content.find('\n', line_start) };
    size_t const line_end{ nl == std::string_view::npos ? content.size() : nl };
    auto const line{ content.substr(line_start, line_end - line_start) };

    if (auto const d{ parse_directive_line(line) }) {
      if (std::ranges::find(seen, d->key) != seen.end()) {
        throw_runtime_error({ "'@envy ", d->key, "' appears twice; give it once" });
      }
      seen.push_back(d->key);
      on_directive(d->key,
                   d->value,
                   envy_directive_span{ .line_begin = line_start,
                                        .line_end = line_end,
                                        .value_begin = line_start + d->value_begin,
                                        .value_end = line_start + d->value_end });
    } else if (auto const body{ line.find_first_not_of(" \t\r") };
               body != std::string_view::npos && line.compare(body, 2, "--") != 0) {
      break;  // first line of code ends the header; a directive below it is not one
    }

    if (nl == std::string_view::npos) { break; }
    line_start = nl + 1;
  }
}

using bundle_alias_map = std::unordered_map<std::string, pkg_cfg::bundle_source>;
using bundle_pkg_map = std::unordered_map<std::string, pkg_cfg *>;

// What every PACKAGES entry of one manifest is parsed against. A subproject's entry
// carries its own anchor and alias table, so both maps are keyed per entry, not global.
struct manifest_parse_ctx {
  std::filesystem::path const &root_path;
  bundle_alias_map const &root_bundles;
  bundle_pkg_map &bundle_pkgs;
  // Aliases of a subproject's BUNDLES table, parsed once per table rather than per entry.
  std::unordered_map<void const *, bundle_alias_map> subproject_bundles{};

  // A subproject entry's provenance is the file that wrote it, not the root that spliced
  // it in: that file is what a conflict message must name and what keys a custom fetch.
  pkg_decl_origin origin_for(sol::table const &entry) const {
    auto base{ sol_util_get_optional<std::string>(entry, kEnvyBaseKey, "Package") };
    return base ? pkg_decl_origin{ std::move(*base) } : pkg_decl_origin{ root_path };
  }

  // A subproject entry's own aliases win: its manifest wrote the reference. Falls back
  // to the root map, so a superproject can still name a bundle for a subproject's entry.
  pkg_cfg::bundle_source const *find_alias(sol::table const &entry,
                                           std::string const &alias,
                                           pkg_decl_origin const &origin) {
    if (sol::object const tbl{ entry[kEnvyBundlesKey] }; tbl.is<sol::table>()) {
      sol::table const sub{ tbl.as<sol::table>() };
      auto const [it, inserted]{ subproject_bundles.try_emplace(sub.pointer()) };
      if (inserted) { it->second = bundle::parse_aliases(sub, origin); }
      if (auto const found{ it->second.find(alias) }; found != it->second.end()) {
        return &found->second;
      }
    }
    auto const found{ root_bundles.find(alias) };
    return found == root_bundles.end() ? nullptr : &found->second;
  }
};

// Parse optional `setup` field: array of SETUP pair names to select.
// Selection is explicit-only and unions across referrers (manifest entries here;
// dependency entries parse theirs in phase_spec_fetch).
void parse_setup_field(sol::table const &table, pkg_cfg *cfg) {
  sol::object setup_obj{ table["setup"] };
  if (!setup_obj.valid() || setup_obj.get_type() == sol::type::lua_nil) { return; }
  if (setup_obj.get_type() != sol::type::table) {
    throw_runtime_error({ "Package 'setup' field must be a table of pair names" });
  }

  std::vector<std::string> names;
  sol::table t{ setup_obj.as<sol::table>() };
  for (size_t i{ 1 }; i <= t.size(); ++i) {
    sol::object elem{ t[i] };
    if (!elem.is<std::string>() || elem.as<std::string>().empty()) {
      throw_runtime_error({ "Package 'setup' entries must be non-empty strings" });
    }
    names.push_back(elem.as<std::string>());
  }
  cfg->setup = std::move(names);
}

// `vendor = true` derives a name under VENDOR_ROOT; a string is that exact directory.
// `false` and absent both mean not vendored, so the field toggles without being deleted.
// `vendor` is true/false, an override path, or a table spelling those out: `path` is the
// override, `auto_sync = false` exempts the copy from the wipe-and-recopy repair.
constexpr std::string_view kVendorKeys[]{ "auto_sync", "path" };

void parse_vendor_table(sol::table const &spec, pkg_cfg *cfg) {
  sol_util_reject_unknown_keys(spec, kVendorKeys, "Package 'vendor'");

  auto path{ sol_util_get_optional<std::string>(spec, "path", "Package 'vendor'") };
  if (path && path->empty()) {
    throw_runtime_error(
        { "Package 'vendor' path cannot be empty; omit it to derive one" });
  }
  cfg->vendor = path ? std::move(*path) : std::string{};
  cfg->vendor_auto_sync =
      sol_util_get_optional<bool>(spec, "auto_sync", "Package 'vendor'");
}

void parse_vendor_field(sol::table const &table, pkg_cfg *cfg) {
  sol::object vendor_obj{ table["vendor"] };
  if (!vendor_obj.valid() || vendor_obj.get_type() == sol::type::lua_nil) { return; }

  if (vendor_obj.get_type() == sol::type::boolean) {
    if (vendor_obj.as<bool>()) { cfg->vendor = std::string{}; }
    return;
  }
  if (vendor_obj.is<std::string>()) {
    std::string path{ vendor_obj.as<std::string>() };
    if (path.empty()) {
      throw_runtime_error(
          { "Package 'vendor' path cannot be empty; use vendor = true to derive one" });
    }
    cfg->vendor = std::move(path);
    return;
  }
  if (vendor_obj.is<sol::table>()) {
    parse_vendor_table(vendor_obj.as<sol::table>(), cfg);
    return;
  }
  throw_runtime_error(
      { "Package 'vendor' must be a boolean, a project-relative path, "
        "or a table of { path, auto_sync }" });
}

// Keys a manifest PACKAGES entry that names a bundle may carry. The non-bundle shape's
// set lives with pkg_cfg::parse, which owns that table.
constexpr std::string_view kBundlePackageKeys[]{
  kEnvyBaseKey, kEnvyBundlesKey, "bundle", "needed_by", "options",
  "platforms",  "product",       "setup",  "spec",      "vendor"
};

// A sequence of strings and nothing else; nullopt for anything more.
std::optional<std::vector<std::string>> string_sequence(sol::object const &obj) {
  if (obj.get_type() != sol::type::table) { return std::nullopt; }
  sol::table const t{ obj.as<sol::table>() };
  size_t entries{ 0 };
  for (auto const &[k, v] : t) {
    if (k.get_type() != sol::type::number || v.get_type() != sol::type::string) {
      return std::nullopt;
    }
    ++entries;
  }
  if (entries != t.size()) { return std::nullopt; }  // holes, or keys past them
  std::vector<std::string> out;
  for (size_t i{ 1 }; i <= entries; ++i) { out.push_back(t.get<std::string>(i)); }
  return out;
}

// An optional `platforms` list, each entry one util_platform_matches knows: darwin, linux
// or windows, optionally -x86_64 or -arm64. A typo would match no host and say nothing.
std::vector<std::string> platforms_of(sol::object const &obj, std::string const &what) {
  if (!obj.valid() || obj.get_type() == sol::type::lua_nil) { return {}; }
  auto list{ string_sequence(obj) };
  if (!list) { throw_runtime_error({ what, " must be a list of strings" }); }
  constexpr std::array<std::string_view, 3> kOs{ "darwin", "linux", "windows" };
  constexpr std::array<std::string_view, 2> kArch{ "x86_64", "arm64" };
  for (auto const &p : *list) {
    std::string_view const v{ p };
    std::size_t const dash{ v.find('-') };
    if (std::ranges::find(kOs, v.substr(0, dash)) != kOs.end() &&
        (dash == std::string_view::npos ||
         std::ranges::find(kArch, v.substr(dash + 1)) != kArch.end())) {
      continue;
    }
    throw_runtime_error({ what,
                          ": unknown platform '",
                          p,
                          "'; one is darwin, linux or windows, optionally with -x86_64 "
                          "or -arm64",
                          p == "posix" ? " ('posix' is @envy platforms' word: list darwin "
                                         "and linux)"
                          : p == "all" ? " (for all of them, leave platforms out)"
                                       : "" });
  }
  return std::move(*list);
}

// Parse a single package entry that may reference a bundle
pkg_cfg *parse_package_entry(sol::object const &entry, manifest_parse_ctx &ctx) {
  // For non-table entries (strings) - use standard parsing (no platforms possible)
  if (!entry.is<sol::table>()) {
    return pkg_cfg::parse(entry, ctx.root_path, pkg_entry_shape::MANIFEST_PACKAGE);
  }

  sol::table table{ entry.as<sol::table>() };
  pkg_decl_origin const origin{ ctx.origin_for(table) };

  // Check for bundle field
  sol::object bundle_obj{ table["bundle"] };
  if (!bundle_obj.valid() || bundle_obj.get_type() == sol::type::lua_nil) {
    // No bundle field - use standard pkg_cfg::parse, then add platforms
    pkg_cfg *cfg{ pkg_cfg::parse(entry, origin, pkg_entry_shape::MANIFEST_PACKAGE) };
    cfg->platforms = platforms_of(table["platforms"], "platforms");
    parse_setup_field(table, cfg);
    parse_vendor_field(table, cfg);
    return cfg;
  }

  // Has bundle field - need to handle bundle reference
  std::string const spec_identity{ [&] {
    auto opt{ sol_util_get_optional<std::string>(table, "spec", "Package") };
    if (!opt.has_value() || opt->empty()) {
      throw_runtime_error({ "Package with 'bundle' field requires 'spec' field" });
    }
    return std::move(*opt);
  }() };

  // Check for source field - can't have both source and bundle
  if (sol::object source_obj{ table["source"] };
      source_obj.valid() && source_obj.get_type() != sol::type::lua_nil) {
    throw_runtime_error({ "Package cannot specify both 'source' and 'bundle' fields" });
  }
  sol_util_reject_unknown_keys(table, kBundlePackageKeys, "Package with 'bundle'");

  pkg_cfg::bundle_source const bundle_src{ [&]() -> pkg_cfg::bundle_source {
    if (bundle_obj.is<std::string>()) {
      std::string const &alias{ bundle_obj.as<std::string>() };
      auto const *src{ ctx.find_alias(table, alias, origin) };
      if (!src) {
        throw_runtime_error(
            { "Bundle alias '",
              alias,
              "' not found in the BUNDLES table of this manifest or of the manifest that "
              "declared it, for spec '",
              spec_identity,
              "'" });
      }
      return *src;
    }
    if (bundle_obj.is<sol::table>()) {
      return bundle::parse_inline(bundle_obj.as<sol::table>(), origin);
    }
    throw_runtime_error({ "Package 'bundle' field must be string (alias) or table" });
  }() };

  // Parse optional fields
  std::string serialized_options{ "{}" };
  sol::object options_obj{ table["options"] };
  if (options_obj.valid() && options_obj.get_type() == sol::type::table) {
    serialized_options = pkg_cfg::serialize_option_table(options_obj);
  }

  std::optional<pkg_phase> needed_by;
  auto needed_by_str{ sol_util_get_optional<std::string>(table, "needed_by", "Package") };
  if (needed_by_str.has_value()) {
    needed_by = pkg_phase_parse_needed_by(*needed_by_str, "Package");
  }

  std::optional<std::string> product{
    sol_util_get_optional<std::string>(table, "product", "Package")
  };

  std::string const bundle_identity{ bundle_src.bundle_identity };

  // The bundle itself is a package; depend on it so it materializes (and reports
  // its own row) before this spec's spec_fetch reads a spec out of it.
  std::vector<pkg_cfg *> source_deps{
    bundle::ensure_pkg_cfg(bundle_src, origin.declaring_file, nullptr, ctx.bundle_pkgs)
  };

  // Create pkg_cfg with bundle source
  pkg_cfg *cfg{ pkg_cfg::pool()->emplace(spec_identity,
                                         std::move(bundle_src),
                                         std::move(serialized_options),
                                         needed_by,
                                         nullptr,  // parent
                                         nullptr,  // weak
                                         std::move(source_deps),
                                         std::move(product),
                                         origin.declaring_file) };

  // Set bundle-related fields
  cfg->bundle_identity = bundle_identity;

  // Parse optional platforms field
  cfg->platforms = platforms_of(table["platforms"], "platforms");

  parse_setup_field(table, cfg);
  parse_vendor_field(table, cfg);
  return cfg;
}

// A sequence of non-empty strings, or throws "<what> <why>".
std::vector<std::string> string_list_of(sol::object const &obj,
                                        std::string const &what,
                                        std::string_view why) {
  auto list{ string_sequence(obj) };
  if (!list || std::ranges::any_of(*list, &std::string::empty)) {
    throw_runtime_error({ what, " ", why });
  }
  return std::move(*list);
}

// A COMMANDS argv: a list of strings starting with a program, placeholders parsed.
std::vector<std::string> command_argv_of(sol::object const &obj, std::string const &what) {
  return product_util_parse_argv(obj, [&](std::string_view why) {
    throw_runtime_error({ what, " ", why });
  });
}

project_command::run_t command_run_of(sol::object const &obj, std::string const &what) {
  switch (obj.get_type()) {
    case sol::type::string: {
      std::string script{ obj.as<std::string>() };
      if (script.empty()) { throw_runtime_error({ what, " is an empty script" }); }
      try {
        product_util_placeholders(script);
      } catch (std::exception const &e) { throw_runtime_error({ what, " ", e.what() }); }
      return script;
    }
    case sol::type::function: return project_command::function{};
    case sol::type::table: return command_argv_of(obj, what);
    default: throw_runtime_error({ what, " must be a list, a function or a script" });
  }
}

project_command::install_t command_install_of(sol::object const &obj,
                                              std::string const &what,
                                              std::vector<pkg_cfg *> const &packages) {
  if (obj.get_type() == sol::type::lua_nil) { return std::monostate{}; }
  if (obj.get_type() == sol::type::boolean) {
    return obj.as<bool>() ? project_command::install_t{ project_command::install_all{} }
                          : project_command::install_t{};
  }
  std::vector<std::string> queries;
  for (auto &q : string_list_of(obj, what, "must be true or a list of package queries")) {
    manifest_match_query(packages, q, what);  // a typo fails on every host
    if (std::ranges::find(queries, q) == queries.end()) {
      queries.push_back(std::move(q));
    }
  }
  return queries.empty() ? project_command::install_t{}
                         : project_command::install_t{ std::move(queries) };
}

std::vector<std::pair<std::string, std::string>> command_env_of(sol::object const &obj,
                                                                std::string const &what) {
  if (obj.get_type() != sol::type::table) {
    throw_runtime_error({ what, " must map variable names to strings" });
  }
  std::vector<std::pair<std::string, std::string>> env;
  for (auto const &[k, v] : obj.as<sol::table>()) {
    if (k.get_type() != sol::type::string || v.get_type() != sol::type::string) {
      throw_runtime_error({ what, " must map variable names to strings" });
    }
    std::string name{ k.as<std::string>() };
    std::string value{ v.as<std::string>() };
    if (!env_name_valid(name)) {
      throw_runtime_error(
          { what, ".", name, " is not a valid variable name ([A-Za-z_][A-Za-z0-9_]*)" });
    }
    if (util_iequals_ascii(std::string_view{ name }.substr(0, 5), "ENVY_")) {
      throw_runtime_error(
          { what, ".", name, ": names starting with ENVY_ are reserved for envy" });
    }
    try {
      product_util_placeholders(value);
    } catch (std::exception const &e) {
      throw_runtime_error({ what, ".", name, " ", e.what() });
    }
    env.emplace_back(std::move(name), std::move(value));
  }
  util_sort(env);
  return env;
}

// One COMMANDS value: a bare script, list or function is `{ run = ... }`.
project_command command_of(std::string name,
                           sol::object const &obj,
                           std::string const &what,
                           std::vector<pkg_cfg *> const &packages) {
  project_command c{ .name = std::move(name),
                     .run = project_command::product{},
                     .install = {},
                     .env = {},
                     .cwd = std::nullopt,
                     .platforms = {} };
  bool fields{ false };
  bool empty{ true };
  if (obj.get_type() == sol::type::table) {
    for (auto const &[k, _] : obj.as<sol::table>()) {
      empty = false;
      fields = fields || k.get_type() == sol::type::string;
    }
  }
  if (!fields) {
    if (obj.get_type() == sol::type::table && empty) {
      throw_runtime_error({ what, " is empty; give it a run, an install or both" });
    }
    c.run = command_run_of(obj, what);
    return c;
  }

  constexpr std::string_view kFields[]{ "cwd", "env", "install", "platforms", "run" };
  for (auto const &[k, v] : obj.as<sol::table>()) {
    if (k.get_type() != sol::type::string ||
        std::ranges::find(kFields, k.as<std::string_view>()) == std::end(kFields)) {
      throw_runtime_error({ what,
                            " has ",
                            k.get_type() == sol::type::string
                                ? "unknown field '" + k.as<std::string>() + "'"
                                : std::string{ "a list entry beside its fields" },
                            "; fields are cwd, env, install, platforms and run" });
    }
    std::string const field{ k.as<std::string>() };
    std::string const at{ what + "." + field };
    if (field == "run") {
      c.run = command_run_of(v, at);
    } else if (field == "install") {
      c.install = command_install_of(v, at, packages);
    } else if (field == "env") {
      c.env = command_env_of(v, at);
    } else if (field == "cwd") {
      if (v.get_type() != sol::type::string || v.as<std::string>().empty()) {
        throw_runtime_error({ at, " must be a directory" });
      }
      c.cwd = v.as<std::string>();
    } else {
      c.platforms = platforms_of(v, at);
    }
  }
  return c;
}

// The optional COMMANDS global: bin-dir name -> command. Which package provides what each
// names, install checks; an install query that matches nothing fails here, on any host.
std::vector<project_command> parse_commands(sol::object const &obj,
                                            std::filesystem::path const &manifest_path,
                                            std::vector<pkg_cfg *> const &packages) {
  std::vector<project_command> out;
  if (!obj.valid() || obj.get_type() == sol::type::lua_nil) { return out; }
  std::string const where{ util_path_to_utf8(manifest_path) + ": COMMANDS" };
  if (obj.get_type() != sol::type::table) {
    throw_runtime_error({ where,
                          " must map bin-dir names to commands, e.g. "
                          "COMMANDS = { fmt = \"{{clang-format}} -i src/*.c\" }" });
  }
  for (auto const &[k, v] : obj.as<sol::table>()) {
    if (k.get_type() != sol::type::string) {
      throw_runtime_error({ where, " must map bin-dir names to commands, not list them" });
    }
    std::string name{ k.as<std::string>() };
    std::string const what{ where + "[\"" + name + "\"]" };
    if (auto const why{ product_util_bin_name_error(name) }) {
      throw_runtime_error({ what, ": the name ", *why });
    }
    out.push_back(command_of(std::move(name), v, what, packages));
  }
  util_sort(out, [](project_command const &a, project_command const &b) {
    return a.name < b.name;
  });
  return out;
}

// Parse the optional PACKAGE_DEPOTS global: list of URI strings and/or
// { DEPENDS = {...}, FETCH = function } tables.
std::vector<manifest::depot_source> parse_package_depots(sol::object const &depots_obj) {
  std::vector<manifest::depot_source> depots;

  if (!depots_obj.valid() || depots_obj.get_type() == sol::type::lua_nil) {
    return depots;
  }
  if (depots_obj.get_type() != sol::type::table) {
    throw_runtime_error(
        { "PACKAGE_DEPOTS must be a table of URI strings or {DEPENDS, FETCH} tables" });
  }

  sol::table t{ depots_obj.as<sol::table>() };
  for (size_t i{ 1 }; i <= t.size(); ++i) {
    std::string const label{ "PACKAGE_DEPOTS[" + std::to_string(i) + "]" };
    sol::object entry{ t[i] };

    if (entry.is<std::string>()) {
      std::string url{ entry.as<std::string>() };
      if (url.empty()) {
        throw_runtime_error({ label, " must be a non-empty URI string" });
      }
      depots.push_back(manifest::depot_uri{ std::move(url) });
      continue;
    }

    if (entry.get_type() != sol::type::table) {
      throw_runtime_error({ label, " must be a URI string or a {DEPENDS, FETCH} table" });
    }

    sol::table et{ entry.as<sol::table>() };
    if (sol::object fetch_obj{ et["FETCH"] };
        !fetch_obj.valid() || fetch_obj.get_type() != sol::type::function) {
      throw_runtime_error({ label, " requires a FETCH function" });
    }

    manifest::depot_fetch_fn fn{ .depends = {}, .lua_index = i };
    if (sol::object dep_obj{ et["DEPENDS"] };
        dep_obj.valid() && dep_obj.get_type() != sol::type::lua_nil) {
      if (dep_obj.get_type() != sol::type::table) {
        throw_runtime_error({ label, " DEPENDS must be a table of package identities" });
      }
      sol::table dt{ dep_obj.as<sol::table>() };
      for (size_t j{ 1 }; j <= dt.size(); ++j) {
        sol::object d{ dt[j] };
        if (!d.is<std::string>() || d.as<std::string>().empty()) {
          throw_runtime_error({ label, " DEPENDS entries must be non-empty strings" });
        }
        fn.depends.push_back(d.as<std::string>());
      }
    }
    depots.push_back(std::move(fn));
  }

  return depots;
}

// parse_shell_config_from_lua returns the flat variant; DEFAULT_SHELL stores the
// nested one, where the two custom forms share a `custom_shell` arm.
default_shell_value default_shell_from_lua(sol::object const &obj, char const *context) {
  return envy::visit(match{ [](shell_choice c) -> default_shell_value { return c; },
                            [](custom_shell_file const &f) -> default_shell_value {
                              return custom_shell{ f };
                            },
                            [](custom_shell_inline const &i) -> default_shell_value {
                              return custom_shell{ i };
                            } },
                     parse_shell_config_from_lua(obj, context));
}

}  // namespace

// One field for every platform: cache-local names a path relative to the manifest, and a
// relative project path is the same string everywhere. The cache-posix/cache-win split
// existed only because those directives held absolute paths.
cache_root_request envy_meta::cache_request(
    std::optional<std::filesystem::path> cli_override,
    std::filesystem::path const &manifest_dir) const {
  return { .cli_override = std::move(cli_override),
           .cache_local = cache_local,
           .declared_mode = declared_cache_mode,
           .state_dir = state_dir,
           .manifest_dir = manifest_dir };
}

void envy_meta::require_host(std::string_view cmd) const {
  auto const declared{ platforms ? util_parse_platforms(*platforms) : std::nullopt };
  if (!declared || std::ranges::find(*declared, platform::native()) != declared->end()) {
    return;
  }
  char const *const flavor{ platform::native() == platform_id::WINDOWS ? "windows"
                                                                       : "posix" };
  throw_runtime_error({ cmd,
                        ": '@envy platforms \"",
                        *platforms,
                        "\"' excludes this host's OS (",
                        platform::os_name(),
                        "); declare \"",
                        flavor,
                        "\" or \"all\" to work on this project here" });
}

char const *envy_directive_value_problem(std::string_view value) {
  if (value.empty()) { return "empty value"; }
  if (value.front() == ' ' || value.back() == ' ') { return "blank at an end of value"; }
  for (char const c : value) {
    if (c < 0x20 || c > 0x7e) { return "value must be printable ASCII"; }
    if (c == '!' || c == '"') { return "value must not contain '!' or '\"'"; }
  }
  return nullptr;
}

void envy_meta::report_unknown(std::string_view self_version) const {
  if (unknown.empty()) { return; }
  // A removed key lands here too: throwing at parse would stop re-exec to an older pin.
  auto const what{ [&](std::string const &key) {
    return (source.empty() ? std::string{} : source.string() + ": ") +
           (key == "deploy" ? "'@envy deploy' directive removed: install always stamps "
                              "product scripts; delete it"
                            : "unknown '@envy' directive '" + key + "'");
  } };
  if (version == self_version && self_version != "0.0.0") {
    throw_runtime_error({ what(unknown.front()) });
  }
  for (auto const &key : unknown) { tui::warn("%s", what(key).c_str()); }
}

namespace {

envy_meta parse_header(std::string_view content) {
  envy_meta result;

  scan_envy_header(
      content,
      [&result](std::string_view key,
                std::string_view value,
                envy_directive_span const &) {
        auto const boolean{ [&] {
          if (auto const b{ parse_bool_value(value) }) { return *b; }
          throw_runtime_error(
              { "'@envy ", key, "' must be \"true\" or \"false\", got '", value, "'" });
        } };
        if (key == "version") {
          if (!envy_release_version_is_valid(value)) {
            throw_runtime_error(
                { "'@envy version' must be MAJOR.MINOR.PATCH, got '", value, "'" });
          }
          result.version = value;
        } else if (key == "cache-local") {
          if (auto const bad{ validate_project_relative_path(value) }) {
            throw_runtime_error({ "'@envy cache-local' ", *bad, ": '", value, "'" });
          }
          result.cache_local = value;
        } else if (key == "state-dir") {
          if (auto const bad{ validate_project_relative_path(value) }) {
            throw_runtime_error({ "'@envy state-dir' ", *bad, ": '", value, "'" });
          }
          result.state_dir = value;
        } else if (key == "cache-mode") {
          if (value == "local") {
            result.declared_cache_mode = cache_mode::LOCAL;
          } else if (value == "shared") {
            result.declared_cache_mode = cache_mode::SHARED;
          } else {
            throw_runtime_error(
                { "'@envy cache-mode' must be \"local\" or \"shared\", "
                  "got: '",
                  value,
                  "'" });
          }
        } else if (key == "cache-posix" || key == "cache-win") {
          // Removed, not renamed: an unknown key only warns outside its pinned envy, so a
          // rename would hand the project the shared cache with no more than a warning.
          throw_runtime_error(
              { "'@envy ",
                key,
                "' directive removed; use '@envy cache-local' with a path relative to the "
                "manifest, which makes a project-local cache the default. For an absolute "
                "cache root, set ENVY_CACHE_ROOT instead." });
        } else if (key == "mirror") {
          result.mirror = value;
        } else if (key == "sha256sums") {
          if (!envy_release_sha256_hex_is_valid(value)) {
            throw_runtime_error(
                { "'@envy sha256sums' must be exactly 64 hex digits (the sha256 "
                  "of the release's SHA256SUMS file), got: '",
                  value,
                  "'" });
          }
          result.sha256sums = value;
        } else if (key == "bin") {
          if (auto const bad{ validate_unrooted_path(value) }) {
            throw_runtime_error({ "'@envy bin' ", *bad, ": '", value, "'" });
          }
          result.bin = value;
        } else if (key == "bin-dir") {  // the hooks only ever read `bin`
          throw_runtime_error({ "'@envy bin-dir' directive removed; use '@envy bin'" });
        } else if (key == "schema") {
          if (value.size() > 4 || value[0] == '0' ||
              value.find_first_not_of("0123456789") != std::string_view::npos) {
            throw_runtime_error(
                { "'@envy schema' must be a positive integer, got '", value, "'" });
          }
          result.schema = std::stoi(std::string{ value });
        } else if (key == "root") {
          result.root = boolean();
        } else if (key == "platforms") {
          result.platforms = value;  // unchecked: an older envy reads past a newer value
        } else if (key == "package-depot") {
          throw_runtime_error(
              { "'@envy package-depot' directive removed; declare a "
                "PACKAGE_DEPOTS global in the manifest instead, e.g.: "
                "PACKAGE_DEPOTS = { \"",
                value,
                "\" }" });
        } else {
          result.unknown.emplace_back(key);  // judged by report_unknown, after re-exec
        }
      });

  // A sums pin names one release's checksum file, so it is meaningless without the version
  // that selects that release: with the version resolved dynamically (cache `latest`, the
  // mirror's `latest`, GitHub's redirect, or the script's stamped fallback) the pin would
  // describe a different release than the one being downloaded. Fail closed rather than
  // silently skip verification -- a pin that quietly stops verifying is worse than none.
  if (result.sha256sums && !result.version) {
    throw_runtime_error(
        { "'@envy sha256sums' requires '@envy version': a sums pin identifies one "
          "release, "
          "so the version cannot be left to dynamic resolution" });
  }

  return result;
}

}  // namespace

std::vector<std::string> project_command_argv(project_command const &c,
                                              std::vector<std::string> const &fn_argv) {
  return envy::visit(
      match{ [&](project_command::product) {
              return std::vector<std::string>{ "{{" + c.name + "}}" };
            },
             [](std::vector<std::string> const &argv) { return argv; },
             [&](project_command::function) { return fn_argv; },
             [](std::string const &) { return std::vector<std::string>{}; } },
      c.run);
}

std::vector<std::string> project_command_texts(project_command const &c,
                                               std::vector<std::string> const &fn_argv) {
  auto texts{ project_command_argv(c, fn_argv) };
  if (auto const *script{ std::get_if<std::string>(&c.run) }) { texts.push_back(*script); }
  for (auto const &[_, value] : c.env) { texts.push_back(value); }
  return texts;
}

std::filesystem::path envy_meta_bin_dir(std::filesystem::path const &root,
                                        envy_meta const &meta) {
  std::error_code ec;
  auto dir{ meta.bin ? std::filesystem::canonical(root / *meta.bin, ec)
                     : std::filesystem::path{} };
  return ec ? std::filesystem::path{} : dir;
}

envy_meta parse_envy_meta(std::string_view content, std::filesystem::path const &source) {
  try {
    auto meta{ parse_header(content) };
    meta.source = source;
    return meta;
  } catch (std::runtime_error const &e) {
    if (source.empty()) { throw; }
    throw_runtime_error({ source, ": ", e.what() });  // the launchers name the file too
  }
}

std::optional<envy_directive_span> find_envy_directive(std::string_view content,
                                                       std::string_view key) {
  std::optional<envy_directive_span> found;
  scan_envy_header(content,
                   [&found, key](std::string_view k, std::string_view, auto const &span) {
                     if (k == key) { found = span; }
                   });
  return found;
}

namespace {

// One read, reused: the directives are parsed out of the same bytes a caller goes on to
// hand to Lua, and the scan stops at the manifest's first line of code.
manifest_discovery read_manifest(std::filesystem::path manifest_path) {
  auto content{ util_load_file(manifest_path) };
  auto meta{ parse_envy_meta(
      { reinterpret_cast<char const *>(content.data()), content.size() },
      manifest_path) };
  return { std::move(manifest_path), std::move(meta), std::move(content) };
}

}  // namespace

std::optional<manifest_discovery> manifest::discover(
    bool nearest,
    std::filesystem::path const &start_dir) {
  namespace fs = std::filesystem;

  // Non-root manifests encountered during the search. Each was read to reach its root
  // directive, so the winner's bytes are carried out rather than read a second time.
  std::vector<manifest_discovery> candidates;
  auto cur{ start_dir };

  auto const closest_to_root{ [&]() -> std::optional<manifest_discovery> {
    if (candidates.empty()) { return std::nullopt; }
    return std::move(candidates.back());
  } };

  for (;;) {
    auto const manifest_path{ cur / "envy.lua" };
    if (fs::exists(manifest_path)) {
      auto found{ read_manifest(manifest_path) };

      // In nearest (subproject) mode, return the first envy.lua found
      if (nearest) { return found; }

      // Default root=true (stops search); root=false continues upward
      if (!found.meta.root.has_value() || *found.meta.root) { return found; }

      // Non-root manifest: remember and continue searching
      candidates.push_back(std::move(found));
    }

    auto const git_path{ cur / ".git" };
    if (fs::exists(git_path) && fs::is_directory(git_path)) {
      return closest_to_root();  // .git boundary
    }

    auto const parent{ cur.parent_path() };
    if (parent == cur) { return closest_to_root(); }  // filesystem root

    cur = parent;
  }
}

void manifest::trace_resolved(std::filesystem::path const &path,
                              std::filesystem::path const &anchor,
                              char const *mode,
                              bool nearest) {
  ENVY_TRACE(manifest_resolved,
             "",
             .path = path.string(),
             .anchor = anchor.string(),
             .mode = mode,
             .nearest = nearest);
}

std::filesystem::path manifest::discovery_start_dir(
    std::optional<std::filesystem::path> const &project_dir) {
  return project_dir ? util_canonical_path(*project_dir) : std::filesystem::current_path();
}

std::filesystem::path manifest::find_manifest_path(
    std::optional<std::filesystem::path> const &explicit_path,
    bool nearest,
    std::optional<std::filesystem::path> const &project_dir) {
  if (explicit_path) {
    auto const path{ std::filesystem::absolute(*explicit_path) };
    if (!std::filesystem::exists(path)) {
      throw_runtime_error({ "manifest not found: ", path });
    }
    trace_resolved(path, {}, "explicit", nearest);
    return path;
  } else {
    auto const start{ discovery_start_dir(project_dir) };
    if (auto const discovered{ discover(nearest, start) }) {
      trace_resolved(discovered->path, start, project_dir ? "project" : "cwd", nearest);
      return discovered->path;
    }
    throw_runtime_error({ "manifest not found (discovery from ", start, ")" });
  }
}

manifest_discovery manifest::find_and_discover(
    std::optional<std::filesystem::path> const &explicit_path,
    bool nearest,
    std::optional<std::filesystem::path> const &project_dir) {
  if (explicit_path) {
    return read_manifest(find_manifest_path(explicit_path, nearest, project_dir));
  }

  auto const start{ discovery_start_dir(project_dir) };
  auto found{ discover(nearest, start) };
  if (!found) {
    throw_runtime_error({ "manifest not found (discovery from ", start, ")" });
  }

  trace_resolved(found->path, start, project_dir ? "project" : "cwd", nearest);
  return std::move(*found);
}

std::unique_ptr<manifest> manifest::load(std::filesystem::path const &manifest_path,
                                         cache *c) {
  tui::debug("Loading manifest from file: %s", manifest_path.string().c_str());
  return load(util_load_file(manifest_path), manifest_path, c);
}

std::unique_ptr<manifest> manifest::load(std::vector<unsigned char> const &content,
                                         std::filesystem::path const &manifest_path,
                                         cache *c) {
  tui::debug("Loading manifest (%zu bytes)", content.size());
  // Ensure null-termination for Lua (create string with guaranteed null terminator)
  std::string const script{ reinterpret_cast<char const *>(content.data()),
                            content.size() };

  auto meta{ parse_envy_meta(script, manifest_path) };

  if (!meta.bin) {
    throw_runtime_error(
        { "Manifest missing required '@envy bin' directive.\n"
          "Add to manifest header, e.g.: -- @envy bin \"tools\"" });
  }

  auto const project_root{ manifest_path.empty()
                               ? std::filesystem::path{}
                               : util_canonical_path(manifest_path).parent_path() };
  auto const inputs{ std::make_shared<blake3_stream>() };
  inputs->update(content.data(), content.size());
  auto state{ sol_util_make_lua_state() };
  lua_envy_install(*state, project_root);
  lua_envy_subproject_install(*state, meta.version, manifest_path, inputs);
  // Replaces the refusal every other Lua state carries: this is manifest scope.
  lua_envy_loadenv_bundle_install(*state, c, manifest_path, project_root);

  // Use manifest path as chunk name so debug.getinfo can find it for envy.loadenv()
  std::string const chunk_name{ "@" + manifest_path.string() };
  if (sol::protected_function_result const result{
          state->safe_script(script, sol::script_pass_on_error, chunk_name) };
      !result.valid()) {
    sol::error err = result;
    throw_runtime_error({ "Failed to execute manifest script: ", err.what() });
  }

  lua_envy_subproject_validate_root_globals(*state);

  auto m{ std::make_unique<manifest>() };
  m->manifest_path = manifest_path;
  m->project_root = project_root;
  m->meta = std::move(meta);
  auto const digest{ inputs->finalize() };
  m->inputs_digest = util_bytes_to_hex(digest.data(), digest.size());
  m->lua_ = std::move(state);  // Keep lua state alive for DEFAULT_SHELL access

  auto const bundles{ bundle::parse_aliases((*m->lua_)["BUNDLES"], manifest_path) };

  // Bundles become BUNDLE_ONLY packages (see bundle::ensure_pkg_cfg). Custom-fetch
  // bundles are also roots: their fetch function lives in this manifest's BUNDLES
  // table, so they run whether or not a package references them. Every other bundle
  // is created on first reference below and pulled in as a source dependency.
  std::unordered_map<std::string, pkg_cfg *> bundle_pkgs;
  std::vector<std::string> custom_fetch_aliases;
  for (auto const &[alias, bundle_src] : bundles) {
    if (std::holds_alternative<pkg_cfg::custom_fetch_source>(bundle_src.fetch_source)) {
      custom_fetch_aliases.push_back(alias);
    }
  }
  util_sort(custom_fetch_aliases);  // BUNDLES hashes; root order must not
  for (auto const &alias : custom_fetch_aliases) {
    m->packages.push_back(
        bundle::ensure_pkg_cfg(bundles.at(alias), manifest_path, nullptr, bundle_pkgs));
  }

  sol::object packages_obj = (*m->lua_)["PACKAGES"];
  if (!packages_obj.valid() || packages_obj.get_type() != sol::type::table) {
    throw_runtime_error({ "Manifest must define 'PACKAGES' global as a table" });
  }

  sol::table packages_table = packages_obj.as<sol::table>();

  manifest_parse_ctx parse_ctx{ .root_path = manifest_path,
                                .root_bundles = bundles,
                                .bundle_pkgs = bundle_pkgs };
  for (size_t i{ 1 }; i <= packages_table.size(); ++i) {
    // One wrapper for the whole loop: every throw below names its own problem, and this
    // is the only place that knows which entry of which file raised it.
    try {
      m->packages.push_back(parse_package_entry(packages_table[i], parse_ctx));
    } catch (std::exception const &e) {
      throw_runtime_error({ manifest_path, ": PACKAGES[", i, "]: ", e.what() });
    }
  }

  m->package_depots = parse_package_depots((*m->lua_)["PACKAGE_DEPOTS"]);

  if (sol::object vendor_root_obj{ (*m->lua_)["VENDOR_ROOT"] };
      vendor_root_obj.valid() && vendor_root_obj.get_type() != sol::type::lua_nil) {
    if (!vendor_root_obj.is<std::string>()) {
      throw_runtime_error(
          { manifest_path, ": VENDOR_ROOT must be a project-relative path string" });
    }
    m->vendor_root = vendor_root_obj.as<std::string>();
  }

  m->commands = parse_commands((*m->lua_)["COMMANDS"], manifest_path, m->packages);
  return m;
}

pkg_cfg const *manifest_match_query(std::vector<pkg_cfg *> const &packages,
                                    std::string const &query,
                                    std::string_view what) {
  // Distinct packages, not entries: envy.subproject can splice two declarations of one
  // key, which ensure_pkg treats as one package. Sorted so the message is reproducible.
  std::map<std::string, pkg_cfg const *> matches;
  for (auto const *pkg : packages) {
    if (pkg_key const key{ *pkg }; key.matches(query)) {
      matches.try_emplace(key.canonical(), pkg);
    }
  }
  if (matches.empty()) {
    throw_runtime_error({ what, ": query '", query, "' not found in manifest" });
  }
  // First-wins would pick whichever entry the manifest happened to list first; make the
  // author say which one.
  if (matches.size() > 1) {
    std::string names;
    for (auto const &[canonical, _] : matches) {
      names += (names.empty() ? "" : ", ") + canonical;
    }
    throw_runtime_error({ what, ": query '", query, "' is ambiguous: ", names });
  }
  return matches.begin()->second;
}

project_command const *manifest::find_command(std::string_view name) const {
  auto const it{ std::ranges::lower_bound(
      commands,
      name,
      [](std::string_view a, std::string_view b) { return a < b; },
      &project_command::name) };
  return it != commands.end() && it->name == name ? &*it : nullptr;
}

std::vector<std::string> manifest::call_command_fn(
    std::string const &name,
    std::vector<std::string> const &args) const {
  std::lock_guard const lock(lua_mutex_);
  std::string const what{ "COMMANDS[\"" + name + "\"]" };
  if (!lua_) { throw_runtime_error({ what, ": manifest Lua state unavailable" }); }

  sol::state_view lua{ *lua_ };
  sol::protected_function const fn{ [&]() -> sol::protected_function {
    if (sol::object const commands_obj{ lua["COMMANDS"] }; commands_obj.is<sol::table>()) {
      sol::object const entry{ commands_obj.as<sol::table>()[name] };
      sol::object const run{ entry.is<sol::table>() ? entry.as<sol::table>()["run"]
                                                    : entry };
      if (run.is<sol::protected_function>()) { return run.as<sol::protected_function>(); }
    }
    throw_runtime_error({ what, ": its run function is gone from COMMANDS" });
  }() };

  sol::table args_table{ lua.create_table(static_cast<int>(args.size()), 0) };
  for (size_t i{ 0 }; i < args.size(); ++i) { args_table[i + 1] = args[i]; }
  sol::protected_function_result result{ fn(args_table) };
  if (!result.valid()) {
    sol::error err = result;
    throw_runtime_error({ what, ".run failed: ", err.what() });
  }
  return command_argv_of(result.get<sol::object>(), what + ".run's result");
}

std::unique_ptr<manifest> manifest::load(char const *script,
                                         std::filesystem::path const &manifest_path,
                                         cache *c) {
  tui::debug("Loading manifest from C string");
  return load(std::vector<unsigned char>(script, script + std::strlen(script)),
              manifest_path,
              c);
}

vendor_plan manifest::resolve_vendor_plan() const {
  std::vector<vendor_request> requests;
  for (auto const *cfg : packages) {
    if (!cfg->vendor) { continue; }
    // A package excluded here never becomes a pkg, so a linux-only and a darwin-only
    // package may name the same destination.
    if (!util_platform_matches(cfg->platforms,
                               platform::os_name(),
                               platform::arch_name())) {
      continue;
    }
    requests.push_back({ .key = pkg_key{ *cfg },
                         .path_override = cfg->vendor->empty()
                                              ? std::nullopt
                                              : std::optional{ *cfg->vendor },
                         .auto_sync = cfg->vendor_auto_sync.value_or(true) });
  }
  if (requests.empty()) { return {}; }

  // What a destination's wipe must never take with it: envy's own files, and git's.
  std::filesystem::path const root{ manifest_path.parent_path() };
  std::vector<std::filesystem::path> reserved{ manifest_path, root / ".git" };
  if (meta.bin) { reserved.push_back((root / *meta.bin).lexically_normal()); }
  return vendor_resolve(requests, vendor_root, root, reserved);
}

default_shell_decl manifest::get_default_shell() const {
  std::lock_guard const lock(lua_mutex_);

  if (!lua_) { return {}; }

  sol::object default_shell_obj{ (*lua_)["DEFAULT_SHELL"] };
  if (!default_shell_obj.valid()) { return {}; }

  if (default_shell_obj.is<sol::protected_function>()) { return { .is_function = true }; }

  // A table carrying SHELL is the {DEPENDS, SHELL} wrapper; any other table is the
  // custom-shell value form, whose 'file'/'inline' keys cannot collide with it.
  if (default_shell_obj.is<sol::table>()) {
    sol::table wrapper{ default_shell_obj.as<sol::table>() };
    sol::object shell_obj{ wrapper["SHELL"] };
    bool const has_shell{ shell_obj.valid() &&
                          shell_obj.get_type() != sol::type::lua_nil };

    default_shell_decl decl{ .is_function = shell_obj.is<sol::protected_function>() };

    if (sol::object dep_obj{ wrapper["DEPENDS"] };
        dep_obj.valid() && dep_obj.get_type() != sol::type::lua_nil) {
      if (!dep_obj.is<sol::table>()) {
        throw_runtime_error(
            { "DEFAULT_SHELL DEPENDS must be a table of package identities" });
      }
      sol::table dt{ dep_obj.as<sol::table>() };
      for (size_t i{ 1 }; i <= dt.size(); ++i) {
        sol::object d{ dt[i] };
        if (!d.is<std::string>() || d.as<std::string>().empty()) {
          throw_runtime_error(
              { "DEFAULT_SHELL DEPENDS entries must be non-empty strings" });
        }
        decl.depends.push_back(d.as<std::string>());
      }
    }

    // Only a function is evaluated after its DEPENDS install; a value form is read
    // here, before any package exists, so it could never name one. Checked outside the
    // SHELL branch: a DEPENDS table missing SHELL used to fall through to the value
    // form below, which read the wrapper's own keys as a shell and dropped DEPENDS.
    if (!decl.depends.empty() && !decl.is_function) {
      throw_runtime_error({ "DEFAULT_SHELL DEPENDS requires SHELL to be a function" });
    }
    if (has_shell) {
      if (!decl.is_function) {
        decl.value = default_shell_from_lua(shell_obj, "DEFAULT_SHELL.SHELL");
      }
      return decl;
    }
  }

  return { .value = default_shell_from_lua(default_shell_obj, "DEFAULT_SHELL") };
}

default_shell_value manifest::run_default_shell_fn(void *phase_ctx) const {
  std::lock_guard const lock(lua_mutex_);

  if (!lua_) { throw_runtime_error({ "DEFAULT_SHELL: manifest Lua state unavailable" }); }

  sol::state_view lua_view{ *lua_ };

  sol::protected_function const shell_func{ [&]() -> sol::protected_function {
    sol::object obj{ lua_view["DEFAULT_SHELL"] };
    if (obj.is<sol::protected_function>()) { return obj.as<sol::protected_function>(); }
    if (obj.is<sol::table>()) {
      sol::object nested{ obj.as<sol::table>()["SHELL"] };
      if (nested.is<sol::protected_function>()) {
        return nested.as<sol::protected_function>();
      }
    }
    throw_runtime_error({ "DEFAULT_SHELL: function not found" });
  }() };

  // RAII guard to clear registry on scope exit (including exceptions)
  struct registry_guard {
    sol::state_view &lua;
    ~registry_guard() { lua.registry()[ENVY_PHASE_CTX_RIDX] = sol::lua_nil; }
  } guard{ lua_view };

  lua_view.registry()[ENVY_PHASE_CTX_RIDX] = phase_ctx;

  sol::protected_function_result result{ shell_func() };
  if (!result.valid()) {
    sol::error err = result;
    throw_runtime_error({ "DEFAULT_SHELL function failed: ", err.what() });
  }

  return default_shell_from_lua(result.get<sol::object>(), "DEFAULT_SHELL function");
}

std::optional<std::string> manifest::run_bundle_fetch(
    std::string const &bundle_identity,
    void *phase_ctx,
    std::filesystem::path const &tmp_dir) const {
  std::lock_guard const lock(lua_mutex_);

  if (!lua_) { return "manifest Lua state unavailable"; }

  auto const fetch_func{ find_fetch_function(
      *lua_,
      { .what = fetch_fn_query::kind::BUNDLE, .identity = bundle_identity }) };
  if (!fetch_func) { return "bundle fetch function not found: " + bundle_identity; }

  // RAII guard to clear registry on scope exit (including exceptions)
  sol::state_view lua_view{ *lua_ };
  struct registry_guard {
    sol::state_view &lua;
    ~registry_guard() { lua.registry()[ENVY_PHASE_CTX_RIDX] = sol::lua_nil; }
  } guard{ lua_view };

  lua_view.registry()[ENVY_PHASE_CTX_RIDX] = phase_ctx;

  sol::protected_function_result result{ (*fetch_func)(util_normalized_path(tmp_dir)) };
  if (!result.valid()) {
    sol::error err = result;
    return std::string(err.what());
  }

  return std::nullopt;
}

manifest::depot_fetch_result manifest::run_depot_fetch(
    size_t lua_index,
    void *phase_ctx,
    std::filesystem::path const &tmp_dir,
    std::vector<std::pair<std::string, std::string>> const &deps) const {
  std::lock_guard const lock(lua_mutex_);

  std::string const label{ "PACKAGE_DEPOTS[" + std::to_string(lua_index) + "]" };

  if (!lua_) { throw_runtime_error({ label, ": manifest Lua state unavailable" }); }

  sol::state_view lua_view{ *lua_ };

  sol::protected_function const fetch_func{ [&] {
    sol::object depots_obj{ lua_view["PACKAGE_DEPOTS"] };
    if (!depots_obj.valid() || !depots_obj.is<sol::table>()) {
      throw_runtime_error({ label, ": PACKAGE_DEPOTS global not found" });
    }
    sol::object entry{ depots_obj.as<sol::table>()[lua_index] };
    if (!entry.valid() || !entry.is<sol::table>()) {
      throw_runtime_error({ label, ": entry is not a table" });
    }
    sol::object fetch_obj{ entry.as<sol::table>()["FETCH"] };
    if (!fetch_obj.valid() || !fetch_obj.is<sol::function>()) {
      throw_runtime_error({ label, ": FETCH function not found" });
    }
    return fetch_obj.as<sol::protected_function>();
  }() };

  // RAII guard to clear registry on scope exit (including exceptions)
  struct registry_guard {
    sol::state_view &lua;
    ~registry_guard() { lua.registry()[ENVY_PHASE_CTX_RIDX] = sol::lua_nil; }
  } guard{ lua_view };

  lua_view.registry()[ENVY_PHASE_CTX_RIDX] = phase_ctx;

  sol::table ctx{ lua_view.create_table() };
  ctx["tmp_dir"] = util_normalized_path(tmp_dir);
  sol::table deps_table{ lua_view.create_table() };
  for (auto const &[identity, pkg_path] : deps) {
    sol::table d{ lua_view.create_table() };
    d["pkg_path"] = util_normalized_path(pkg_path);
    deps_table[identity] = d;
  }
  ctx["deps"] = deps_table;

  sol::protected_function_result result{ fetch_func(ctx) };
  if (!result.valid()) {
    sol::error err = result;
    throw_runtime_error({ label, " FETCH failed: ", err.what() });
  }

  sol::object ret{ result.get<sol::object>() };
  if (ret.is<std::string>()) { return ret.as<std::string>(); }

  if (ret.get_type() == sol::type::table) {
    std::vector<depot_entry> entries;
    sol::table rt{ ret.as<sol::table>() };
    for (size_t i{ 1 }; i <= rt.size(); ++i) {
      sol::object e{ rt[i] };
      if (e.get_type() != sol::type::table) {
        throw_runtime_error({ label, " FETCH entries must be tables" });
      }
      sol::table et{ e.as<sol::table>() };
      sol::object url_obj{ et["url"] };
      if (!url_obj.is<std::string>() || url_obj.as<std::string>().empty()) {
        throw_runtime_error({ label, " FETCH entries require a non-empty 'url' string" });
      }
      depot_entry de{ url_obj.as<std::string>(), std::nullopt };
      if (sol::object sha_obj{ et["sha256"] };
          sha_obj.valid() && sha_obj.get_type() != sol::type::lua_nil) {
        if (!sha_obj.is<std::string>()) {
          throw_runtime_error({ label, " FETCH entry 'sha256' must be a string" });
        }
        de.sha256 = sha_obj.as<std::string>();
      }
      entries.push_back(std::move(de));
    }
    return entries;
  }

  throw_runtime_error(
      { label,
        " FETCH must return depot manifest text, a path to it, or an entries table" });
}

}  // namespace envy
