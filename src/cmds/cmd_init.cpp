#include "cmd_init.h"

#include "bootstrap.h"
#include "cache.h"
#include "embedded_init_resources.h"  // Generated from cmake/EmbedResource.cmake
#include "envy_release.h"
#include "fetch.h"
#include "luarc.h"
#include "manifest.h"
#include "platform.h"
#include "reexec.h"
#include "self_deploy.h"
#include "sha256.h"
#include "tui.h"
#include "tui_actions.h"
#include "util.h"

#include "cli_parse.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#ifndef ENVY_VERSION_STR
#error "ENVY_VERSION_STR must be defined by the build system"
#endif

namespace envy {

namespace fs = std::filesystem;

cli_cmd &cmd_init::register_cli(cli_cmd &app, cfg &c) {
  auto &sub{ app.sub("init", "Initialize envy project with bootstrap scripts") };
  sub.pos("project-dir", c.project_dir, "Project directory for manifest").required();
  sub.pos("bin-dir", c.bin_dir, "Directory for bootstrap scripts").required();
  sub.opt("--mirror", c.mirror, "Override download mirror URL");
  sub.opt("--envy-version",
          c.envy_version,
          "Initialize the project at this envy version instead of this binary's, "
          "re-execing into it (downloading it if the cache lacks it)");
  sub.flag("--pin-sums",
           c.pin_sums,
           "Fetch this release's SHA256SUMS and pin its hash in @envy sha256sums, so "
           "bootstrap attests every envy binary it downloads");
  sub.opt("--deploy", c.deploy, "Set @envy deploy directive (true/false)");
  sub.opt("--root", c.root, "Set @envy root directive (true/false)");
  sub.opt("--platform",
          c.platform_flag,
          "OSs the project serves, stamped as @envy platforms: posix, windows, or all")
      .required()
      .one_of("posix,windows,all");
  return sub;
}

namespace {

std::string get_manifest_template() {
  return util_unpack_resource(embedded::kManifestTemplate);
}

void replace_all(std::string &s, std::string_view from, std::string_view to) {
  size_t pos{ 0 };
  while ((pos = s.find(from, pos)) != std::string::npos) {
    s.replace(pos, from.length(), to);
    pos += to.length();
  }
}

// Download this release's SHA256SUMS and return its own sha256, the value that
// `@envy sha256sums` pins. Fetched rather than computed locally: the pin has to describe
// the published file byte-for-byte, and this binary has no copy of it.
std::string fetch_sums_pin(std::optional<std::string> const &mirror) {
  auto const url{ envy_release_sums_url(
      envy_release_mirror(std::getenv("ENVY_MIRROR"), mirror),
      ENVY_VERSION_STR) };

  auto const tmp{ platform::create_unique_temp_dir("envy-init-sums") };
  scoped_path_cleanup const cleanup{ tmp };
  auto const dest{ tmp / std::string{ kEnvyReleaseSumsFile } };

  tui::info("Fetching %s for %s",
            std::string{ kEnvyReleaseSumsFile }.c_str(),
            url.c_str());
  std::vector<std::string> const labels{ std::string{ kEnvyReleaseSumsFile } };
  auto const results{
    tui_actions::fetch_tracked({ fetch_request_from_url(url, dest) }, "init", labels)
  };
  if (results.empty()) {
    throw_runtime_error(
        { "init: --pin-sums: failed to download ", url, ": unknown error" });
  }
  if (auto const *err{ std::get_if<std::string>(&results[0]) }) {
    throw_runtime_error({ "init: --pin-sums: failed to download ", url, ": ", *err });
  }

  auto const hash{ sha256(dest) };
  return util_bytes_to_hex(hash.data(), hash.size());
}

std::string stamp_manifest_placeholders(std::string_view content,
                                        std::optional<std::string> const &mirror,
                                        std::string_view bin_dir,
                                        std::string_view platforms,
                                        std::optional<bool> deploy,
                                        std::optional<bool> root,
                                        std::optional<std::string> const &sums_pin) {
  std::string result{ content };
  replace_all(result, "@@ENVY_VERSION@@", ENVY_VERSION_STR);
  replace_all(result, "@@BIN_DIR@@", bin_dir);
  replace_all(result, "@@PLATFORMS@@", platforms);

  if (sums_pin) {
    replace_all(result,
                "@@SHA256SUMS_DIRECTIVE@@",
                "-- @envy sha256sums \"" + *sums_pin + "\"\n");
  } else {
    replace_all(result, "@@SHA256SUMS_DIRECTIVE@@", "");
  }

  // The manifest is the only place the mirror lands: the bootstrap scripts carry no
  // project configuration and parse `@envy mirror` back out at run time.
  if (mirror.has_value() && !mirror->empty()) {
    replace_all(result, "@@MIRROR_DIRECTIVE@@", "-- @envy mirror \"" + *mirror + "\"\n");
  } else {
    replace_all(result, "@@MIRROR_DIRECTIVE@@", "");
  }

  // Add deploy directive if specified
  if (deploy.has_value()) {
    replace_all(result,
                "@@DEPLOY_DIRECTIVE@@",
                *deploy ? "-- @envy deploy \"true\"\n" : "-- @envy deploy \"false\"\n");
  } else {
    replace_all(result, "@@DEPLOY_DIRECTIVE@@", "");
  }

  // Add root directive if specified
  if (root.has_value()) {
    replace_all(result,
                "@@ROOT_DIRECTIVE@@",
                *root ? "-- @envy root \"true\"\n" : "-- @envy root \"false\"\n");
  } else {
    replace_all(result, "@@ROOT_DIRECTIVE@@", "");
  }

  return result;
}

// Adds envy's project-local state to .gitignore, creating the file when absent. Init-only:
// later commands never touch a tracked file the user owns.
//
// Deliberately more careful than write_luarc, which simply refuses to touch an existing
// file. Appending has failure modes it does not: a .gitignore whose last line
// lacks a newline would fuse with the appended entry into one broken rule that silently
// stops ignoring two things, and `.envy/` is only one of several spellings git treats as
// equivalent.
void ensure_gitignore_entries(fs::path const &project_dir) {
  // Only inside a repo: `envy init` into a plain directory has no business creating one,
  // and into a subdirectory of a repo a nested .gitignore is a surprise.
  if (!fs::exists(project_dir / ".git")) { return; }

  fs::path const path{ project_dir / ".gitignore" };
  static constexpr std::string_view kWanted[]{ ".envy/", ".envy-cache-*" };

  std::string content;
  if (fs::exists(path)) {
    auto const bytes{ util_load_file(path) };
    content.assign(bytes.begin(), bytes.end());
  }

  // Every spelling git honors for the same path, so re-running init cannot duplicate an
  // entry the user already wrote in a different but equivalent form. A '!' negation counts
  // as handled too: they un-ignored it deliberately, and appending would fight them.
  auto const already_ignored{ [&content](std::string_view entry) {
    std::string base{ entry };
    if (!base.empty() && base.back() == '/') { base.pop_back(); }

    std::vector<std::string> accepted;
    for (std::string_view const prefix : { "", "/", "**/", "!", "!/" }) {
      for (std::string_view const suffix : { "", "/" }) {
        accepted.push_back(std::string{ prefix } + base + std::string{ suffix });
      }
    }

    for (size_t pos{ 0 }; pos <= content.size();) {
      auto const nl{ content.find('\n', pos) };
      auto line{ std::string_view{ content }.substr(
          pos,
          nl == std::string::npos ? std::string::npos : nl - pos) };
      while (!line.empty() &&
             (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
        line.remove_suffix(1);
      }
      while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
        line.remove_prefix(1);
      }
      if (std::find(accepted.begin(), accepted.end(), line) != accepted.end()) {
        return true;
      }
      if (nl == std::string::npos) { break; }
      pos = nl + 1;
    }
    return false;
  } };

  std::string additions;
  for (auto const entry : kWanted) {
    if (!already_ignored(entry)) { additions += std::string{ entry } + "\n"; }
  }
  if (additions.empty()) { return; }

  // A missing final newline is the corruption case: without this, `out/` + `.envy/` become
  // the single rule `out/.envy/`.
  if (!content.empty() && content.back() != '\n') { content += '\n'; }
  content += additions;

  util_write_file(path, content);
  tui::info("Updated %s", path.string().c_str());
}

// <bin-dir> names a directory of the project being created, so a relative one resolves
// against <project-dir>, never the cwd: `envy init proj bin` from proj's parent has to
// write proj/bin, not a sibling of proj.
fs::path resolve_bin_dir(fs::path const &project_dir, fs::path const &bin_dir) {
  // Normalized because every message init prints names this path: 'proj/../bin' is the
  // same directory as 'bin', and only one of the two reads as one.
  return (bin_dir.is_absolute() ? bin_dir : project_dir / bin_dir).lexically_normal();
}

// The value '@envy bin' gets: the hop from the manifest to the bin dir. Empty when no
// relative path exists between the two -- different Windows drives -- which is not a
// directive init can write.
std::string project_relative_bin(fs::path const &project_dir, fs::path const &bin_dir) {
  // generic_string: the directive is read on every platform, so it carries '/' even when
  // the host builds the path with '\'.
  return fs::absolute(bin_dir)
      .lexically_normal()
      .lexically_relative(fs::absolute(project_dir).lexically_normal())
      .generic_string();
}

bool bin_dir_escapes_project(std::string_view relative_bin) {
  fs::path const rel{ relative_bin };
  return !rel.empty() && *rel.begin() == "..";
}

void write_manifest(fs::path const &project_dir,
                    std::string_view relative_bin,
                    std::string_view platforms,
                    std::optional<std::string> const &mirror,
                    std::optional<bool> deploy,
                    std::optional<bool> root,
                    std::optional<std::string> const &sums_pin) {
  fs::path const manifest_path{ project_dir / "envy.lua" };
  std::string const content{ stamp_manifest_placeholders(get_manifest_template(),
                                                         mirror,
                                                         relative_bin,
                                                         platforms,
                                                         deploy,
                                                         root,
                                                         sums_pin) };
  util_write_file(manifest_path, content);

  tui::info("Created %s", manifest_path.string().c_str());
}

}  // namespace

cmd_init::cmd_init(cmd_init::cfg cfg,
                   std::optional<std::filesystem::path> const &cli_cache_root)
    : cfg_{ std::move(cfg) }, cli_cache_root_{ cli_cache_root } {}

void cmd_init::execute() {
  // One-shot: refresh an existing project with 'install --sync-only' or 'envy use'.
  if (fs::path const manifest{ cfg_.project_dir / "envy.lua" }; fs::exists(manifest)) {
    throw_runtime_error({ "init: ",
                          manifest,
                          " already exists; restamp with 'envy install --sync-only', "
                          "retarget with 'envy use'" });
  }

  // Before creating anything: the mirror is stamped verbatim as `@envy mirror`.
  if (char const *why{ cfg_.mirror ? envy_directive_value_problem(*cfg_.mirror)
                                   : nullptr }) {
    throw_runtime_error({ "init: --mirror: ", why, ": '", *cfg_.mirror, "'" });
  }

  // Every version this command writes -- the manifest directive, the bootstrap fallback,
  // the cached types -- is the running binary's, so a requested one is honored by handing
  // the whole init to that binary rather than by stamping a number this one is not.
  if (cfg_.envy_version) {
    if (!envy_release_version_is_valid(*cfg_.envy_version)) {
      throw_runtime_error({ "init: invalid version string: ", *cfg_.envy_version });
    }
    // The child inherits this process's argv, so the flag itself must not travel: it is a
    // parent-side instruction, and every release predating it rejects the unknown option.
    // No manifest exists yet, so there are no cache directives to honor: the root is the
    // override or the platform default, and the empty manifest dir says as much.
    envy_meta const req_meta{ .version = cfg_.envy_version, .mirror = cfg_.mirror };
    reexec_if_needed(req_meta,
                     resolve_cache_root(req_meta.cache_request(cli_cache_root_, {})),
                     cfg_.project_dir,
                     { "--envy-version" });
    if (*cfg_.envy_version != ENVY_VERSION_STR) {  // no re-exec, or it landed elsewhere
      tui::warn("init: not re-execing into envy %s; stamping %s instead",
                cfg_.envy_version->c_str(),
                ENVY_VERSION_STR);
    }
  }

  fs::path const bin_dir{ resolve_bin_dir(cfg_.project_dir, cfg_.bin_dir) };
  auto const relative_bin{ project_relative_bin(cfg_.project_dir, bin_dir) };

  // Before anything is created: with no hop to stamp there is no manifest worth writing,
  // and '@envy bin ""' is a project no later command can load.
  if (relative_bin.empty()) {
    throw_runtime_error(
        { "init: no path leads from the project ",
          cfg_.project_dir,
          " to the bin directory ",
          bin_dir,
          "; they sit on different roots, so there is no '@envy bin' to write. Put the "
          "bin directory on the project's own drive." });
  }
  if (auto const bad{ validate_unrooted_path(relative_bin) }) {  // parse_envy_meta's rule
    throw_runtime_error({ "init: '@envy bin' ", *bad, ": '", relative_bin, "'" });
  }
  if (char const *why{ envy_directive_value_problem(relative_bin) }) {
    throw_runtime_error({ "init: '@envy bin' ", why, ": '", relative_bin, "'" });
  }

  // Deploy owns the verdict -- it walks up from the bin dir and only refuses when that
  // lands on a *different* envy.lua -- so this is a warning, not a refusal. Worth saying
  // here anyway: the stamped directive escapes, and init is where the layout is chosen.
  if (cfg_.root.value_or(true) && bin_dir_escapes_project(relative_bin)) {
    tui::warn(
        "init: bin directory %s is outside the project %s; scripts written there "
        "resolve whichever project encloses them, not this one. A nested tree that "
        "means to defer to its parent says so with '--root false'.",
        bin_dir.string().c_str(),
        cfg_.project_dir.string().c_str());
  }

  // Also before creating anything: --pin-sums needs the network, and failing after having
  // written a manifest and two scripts would leave a project half-initialized and
  // unattested. A dev build (0.0.0) has no published release, so this is where that
  // says so.
  std::optional<std::string> sums_pin;
  if (cfg_.pin_sums) { sums_pin = fetch_sums_pin(cfg_.mirror); }

  auto const root{ resolve_user_wide_cache_root(cli_cache_root_) };
  if (!root) {
    throw_runtime_error({ "init: cannot determine a cache root: ",
                          platform::get_default_cache_root_env_vars(),
                          " unset or relative" });
  }
  auto const c{ self_deploy::ensure(*root, cache_mode::SHARED) };  // where types go
  std::error_code ec;

  if (!fs::exists(cfg_.project_dir)) {
    fs::create_directories(cfg_.project_dir, ec);
    if (ec) {
      throw_runtime_error({ "init: failed to create project directory ",
                            cfg_.project_dir,
                            ": ",
                            ec.message() });
    }
  }

  if (!fs::exists(bin_dir)) {
    fs::create_directories(bin_dir, ec);
    if (ec) {
      throw_runtime_error(
          { "init: failed to create bin directory ", bin_dir, ": ", ec.message() });
    }
  }

  // one_of() vetted the value at parse time.
  auto const platforms{ util_parse_platforms(cfg_.platform_flag).value() };
  for (auto const plat : platforms) {
    bootstrap_write_script(bin_dir, plat);
    tui::info("Created %s", bootstrap_script_path(bin_dir, plat).string().c_str());
  }

  extract_lua_ls_types(c->root());
  write_luarc(cfg_.project_dir, envy_meta{});
  ensure_gitignore_entries(cfg_.project_dir);
  // Last: a failed init leaves no envy.lua for the one-shot check to refuse a rerun on.
  write_manifest(cfg_.project_dir,
                 relative_bin,
                 cfg_.platform_flag,
                 cfg_.mirror,
                 cfg_.deploy,
                 cfg_.root,
                 sums_pin);

  tui::info("");
  tui::info("Initialized envy project.");
  tui::info("Next steps:");
  tui::info("  1. Edit %s to add packages",
            (cfg_.project_dir / "envy.lua").string().c_str());
  auto const launcher{ std::ranges::find(platforms, platform::native()) != platforms.end()
                           ? platform::native()
                           : platforms.front() };  // one this init wrote
  tui::info("  2. Run %s install",
            bootstrap_script_path(bin_dir, launcher).string().c_str());
}

}  // namespace envy
