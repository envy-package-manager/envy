#include "deploy.h"

#include "util.h"

#include "bootstrap.h"
#include "embedded_init_resources.h"
#include "embedded_shim.h"
#include "engine.h"
#include "libgit2_util.h"
#include "manifest.h"
#include "platform.h"
#include "reexec.h"
#include "trace.h"
#include "tui.h"

#include "git2.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace envy {

namespace fs = std::filesystem;

namespace {

// The POSIX script's template, or the shim, which every Windows product shares as is.
std::string get_product_script_template(platform_id platform) {
  switch (platform) {
    case platform_id::POSIX: return util_unpack_resource(embedded::kProductScriptPosix);
    case platform_id::WINDOWS: return util_unpack_resource(embedded::kProductShim);
    default:
      throw std::logic_error("unhandled platform_id in get_product_script_template");
  }
}

void replace_all(std::string &s, std::string_view from, std::string_view to) {
  size_t pos{ 0 };
  while ((pos = s.find(from, pos)) != std::string::npos) {
    s.replace(pos, from.length(), to);
    pos += to.length();
  }
}

bool declares(std::vector<platform_id> const &platforms, platform_id plat) {
  return std::find(platforms.begin(), platforms.end(), plat) != platforms.end();
}

// The shim names no product: its file name does.
std::string stamp_product_script(std::string tmpl,
                                 std::string_view product_name,
                                 platform_id platform) {
  if (platform != platform_id::WINDOWS) {
    replace_all(tmpl, "@@PRODUCT_NAME@@", product_name);
  }
  return tmpl;  // LF as embedded; write_product_file owns the newline policy
}

std::string product_file_name(std::string_view product_name, platform_id platform) {
  return std::string{ product_name } + (platform == platform_id::WINDOWS ? ".exe" : "");
}

fs::path product_script_path(fs::path const &bin_dir,
                             std::string_view product_name,
                             platform_id platform) {
  return bin_dir / product_file_name(product_name, platform);
}

// Names a file moved aside: still a temp name, so prune and product keys keep off it.
constexpr std::string_view kAsideTag{ "old-" };
std::string const kAsidePrefix{ std::string{ kUtilTempPrefix } +
                                std::string{ kAsideTag } };

// Windows refuses to replace or delete a running image, or a read-only file, but renames
// either. Passes over an aside a dead envy with this pid left, whose image may still run:
// Windows would not replace that either. Where it went; empty if it stayed.
std::optional<fs::path> move_aside(fs::path const &path) {
  std::error_code ec;
  if (fs::symlink_status(path, ec).type() != fs::file_type::regular) { return {}; }
  for (int attempt{ 0 }; attempt < 64; ++attempt) {
    fs::path aside{ util_temp_sibling(path, kAsideTag) };
    if (fs::symlink_status(aside, ec).type() != fs::file_type::not_found) { continue; }
    fs::rename(path, aside, ec);
    return ec ? std::nullopt : std::optional{ std::move(aside) };
  }
  return {};
}

// A launcher, through util_retry_refused; true if it was written.
bool write_launcher(fs::path const &bin_dir, platform_id plat) {
  bool wrote{ false };
  util_retry_refused([&] { wrote = bootstrap_write_script(bin_dir, plat); });
  return wrote;
}

// Goes now if nothing runs it, else at a later prune.
void drop_aside(fs::path const &aside) {
  std::error_code ec;
  fs::remove(aside, ec);
}

// A POSIX script gets LF and +x; the shim's bytes are written as they are, unless the
// file holds them already. Whatever file holds the path goes: one Windows won't replace
// moves aside, and back if the write still fails.
script_write write_product_file(fs::path const &path,
                                std::string content,
                                platform_id platform) {
  std::error_code ec;
  if (fs::symlink_status(path, ec).type() == fs::file_type::directory) {
    throw_runtime_error(
        { "deploy: ",
          path,
          " is a directory, but that name is a product's in the bin dir" });
  }
  std::string const existing{ util_read_file_or_empty(path) };
  bool const linked{ fs::is_symlink(path, ec) };
  auto const write{ [&] {
    if (linked) {  // even to these bytes: another bin dir's script has its launcher there
      util_write_file(path,
                      content,
                      platform == platform_id::WINDOWS ? util_file_mode::DEFAULT
                                                       : util_file_mode::EXECUTABLE);
      return script_write::UPDATED;
    }
    return platform == platform_id::WINDOWS
               ? util_write_if_changed(path, content, util_file_mode::DEFAULT)
               : util_write_script(path, content, platform);
  } };
  auto const write_or_move_aside{ [&] {
    try {
      return write();
    } catch (std::system_error const &e) {
      // A refusal to replace; a full disk would fail again, with the old file gone.
      auto const aside{ e.code() == std::errc::permission_denied ? move_aside(path)
                                                                 : std::nullopt };
      if (!aside) { throw; }
      try {
        write();
      } catch (...) {
        fs::rename(*aside, path, ec);
        throw;
      }
      drop_aside(*aside);
      return script_write::UPDATED;
    }
  } };
  script_write done{};
  util_retry_refused([&] { done = write_or_move_aside(); });
  if (done == script_write::UPDATED && !existing.empty() &&
      !bootstrap_head_is_envy_managed(existing)) {
    tui::warn("deploy: replaced %s, which envy did not write: the name is a product's",
              path.string().c_str());
  }
  // PATHEXT puts a new <name>.exe ahead of a hand-written <name>.bat or .cmd beside it.
  if (platform == platform_id::WINDOWS && done == script_write::CREATED) {
    for (char const *const ext : { ".bat", ".cmd" }) {
      fs::path const own{ fs::path{ path }.replace_extension(ext) };
      if (fs::is_regular_file(own, ec) && !bootstrap_is_envy_managed(own)) {
        tui::warn(
            "deploy: %s no longer runs: %s runs first; give its work to "
            "COMMANDS[\"%s\"]",
            own.string().c_str(),
            path.filename().string().c_str(),
            path.stem().string().c_str());
      }
    }
  }
  return done;
}

}  // namespace

std::string deploy_stamp_product_script(std::string_view product_name,
                                        platform_id platform) {
  return stamp_product_script(get_product_script_template(platform),
                              product_name,
                              platform);
}

void deploy_verify_bin_dir(fs::path const &bin_dir,
                           fs::path const &manifest_path,
                           envy_meta const &meta) {
  // '@envy root "false"' *declares* that a walk continues past this manifest, so its own
  // bin dir resolving the enclosing project is the stated design, not a layout error. The
  // files deployed there name no path outside the bin dir and carry no project-root stamp,
  // so a nested deploy writes exactly what a standalone one does -- which is what lets a
  // superproject checkout restamp a submodule's committed bin dir in place.
  if (meta.root.has_value() && !*meta.root) {
    tui::debug(
        "deploy: %s declares '@envy root \"false\"'; its scripts resolve whichever "
        "project encloses %s",
        manifest_path.filename().string().c_str(),
        bin_dir.string().c_str());
    return;
  }

  auto const owner{ util_canonical_path(manifest_path) };
  auto const found{ manifest::discover(false, util_canonical_path(bin_dir)) };
  if (found && util_canonical_path(found->path) == owner) { return; }

  std::string const mismatch{ "scripts in " + bin_dir.string() + " resolve " +
                              (found ? found->path.string()
                                     : std::string{ "no manifest" }) +
                              ", not " + owner.string() };

  // Discovery only ever looks for 'envy.lua', so a variant manifest ('--manifest ci.lua')
  // can never be what the scripts resolve -- inherent to that workflow, and no bin dir
  // placement changes it. Finding nothing at all is inert too: those scripts fail loudly,
  // naming the anchor. Either way a warning, not a refusal.
  if (owner.filename() != "envy.lua") {
    tui::warn(
        "deploy: %s; a manifest not named envy.lua is invisible to the upward walk "
        "those scripts do, so they answer for whatever they find instead",
        mismatch.c_str());
    return;
  }
  if (!found) {
    tui::warn(
        "deploy: %s; they cannot resolve this project until the bin directory sits "
        "under a discoverable envy.lua",
        mismatch.c_str());
    return;
  }

  // Resolving a *different* envy.lua is the dangerous case, and the only one a layout fix
  // addresses: the bin dir quietly hands out another project's tools.
  throw_runtime_error(
      { "deploy: ",
        mismatch,
        ".\n"
        "       A root manifest's bin directory has to sit under it: no '.git' between\n"
        "       them, no '..' in '@envy bin', and a '--manifest' inside the bin dir's "
        "own\n"
        "       tree. A nested tree that means to defer to its parent says so with\n"
        "       '@envy root \"false\"'." });
}

namespace {

struct script_counts {
  size_t created{};
  size_t updated{};
  size_t unchanged{};
  fs::path shim;  // the first shim created, which warn_if_git_ignores probes
};

// A `*.exe` rule, common in C and C++ projects, keeps new shims out of a commit that
// takes the .bat files they replace: Windows checkouts lose their tools. A bin dir git
// ignores whole is the project's choice. Never fails.
void warn_if_git_ignores(fs::path const &shim) {
  libgit2_ensure();
  git_repository *raw{ nullptr };
  if (git_repository_open_ext(&raw,
                              util_path_to_utf8(shim.parent_path()).c_str(),
                              0,
                              nullptr)) {
    return;  // no work tree, or one libgit2 won't open
  }
  std::unique_ptr<git_repository, decltype(&git_repository_free)> const repo{
    raw,
    git_repository_free
  };
  char const *const workdir{ git_repository_workdir(repo.get()) };
  std::error_code ec;
  fs::path const rel{ workdir ? fs::relative(shim, util_path_from_utf8(workdir), ec)
                              : fs::path{} };
  if (ec || rel.empty() || *rel.begin() == "..") { return; }
  auto const generic{ [](fs::path const &p) {
    auto const u8{ p.generic_u8string() };
    return std::string{ u8.begin(), u8.end() };
  } };
  auto const ignored{ [&](std::string const &p) {
    int out{ 0 };
    return git_ignore_path_is_ignored(&out, repo.get(), p.c_str()) == 0 && out == 1;
  } };
  std::string const dir{ rel.has_parent_path() ? generic(rel.parent_path()) + "/" : "/" };
  if (!ignored(generic(rel)) || (dir != "/" && ignored(dir))) { return; }
  tui::warn(
      "deploy: git ignores %s, so commits leave Windows checkouts without it; add "
      "'!%s*.exe' to .gitignore",
      generic(rel).c_str(),
      dir.c_str());
}

// A product renamed by case alone: NTFS and APFS keep the old spelling, which the shim
// takes its product from, and a case-sensitive host keeps both files. Each envy file
// whose name differs from a product's by case alone, with that product's name.
std::vector<std::pair<std::string, std::string>> case_renames(
    fs::path const &bin_dir,
    std::vector<std::string> const &names) {
  std::vector<std::pair<std::string, std::string>> out;
  std::error_code ec;
  for (fs::directory_iterator it{ bin_dir, ec }, end; !ec && it != end; it.increment(ec)) {
    std::string const have{ it->path().filename().string() };
    if (std::ranges::find(names, have) != names.end()) { continue; }
    auto const want{ std::ranges::find_if(names, [&](std::string const &n) {
      return util_iequals_ascii(n, have);
    }) };
    if (want != names.end() && bootstrap_is_envy_managed(it->path())) {
      out.emplace_back(have, *want);
    }
  }
  return out;
}

// The bin dir is envy's: a product's script path is written whatever holds it.
script_counts write_product_scripts(fs::path const &bin_dir,
                                    std::vector<product_info> const &products,
                                    std::vector<platform_id> const &platforms) {
  std::string const templates[]{ get_product_script_template(platform_id::POSIX),
                                 get_product_script_template(platform_id::WINDOWS) };
  std::vector<fs::path> paths;
  for (auto const &product : products) {
    for (auto const plat : platforms) {
      if (product.script && util_platform_matches_platform_id(product.platforms, plat)) {
        paths.push_back(product_script_path(bin_dir, product.product_name, plat));
      }
    }
  }
  std::vector<std::string> names;
  for (auto const &p : paths) { names.push_back(p.filename().string()); }
  for (auto const &[have, want] : case_renames(bin_dir, names)) {
    std::error_code ec;
    fs::rename(bin_dir / have, bin_dir / want, ec);
    tui::debug("deploy: %s -> %s%s%s",
               have.c_str(),
               want.c_str(),
               ec ? ": " : "",
               ec ? ec.message().c_str() : "");
  }

  script_counts counts;
  for (auto const &product : products) {
    if (!product.script) { continue; }
    for (auto const plat : platforms) {
      if (!util_platform_matches_platform_id(product.platforms, plat)) { continue; }
      fs::path const script_path{
        product_script_path(bin_dir, product.product_name, plat)
      };

      // No `default`: -Wswitch is what makes a new script_write fail the build here
      // rather than silently trace the wrong action.
      auto const action{ [&]() -> char const * {
        std::string const &tmpl{ templates[plat == platform_id::WINDOWS] };
        switch (write_product_file(script_path,
                                   stamp_product_script(tmpl, product.product_name, plat),
                                   plat)) {
          case script_write::UNCHANGED: ++counts.unchanged; return "unchanged";
          case script_write::CREATED:
            ++counts.created;
            if (plat == platform_id::WINDOWS && counts.shim.empty()) {
              counts.shim = script_path;
            }
            tui::debug("Created product script: %s", script_path.string().c_str());
            return "created";
          case script_write::UPDATED:
            ++counts.updated;
            tui::debug("Updated product script: %s", script_path.string().c_str());
            return "updated";
        }
        throw std::logic_error("unhandled script_write in write_product_scripts");
      }() };
      ENVY_TRACE(deploy_script,
                 "",
                 .product = product.product_name,
                 .platform = plat == platform_id::WINDOWS ? "windows" : "posix",
                 .action = action);
    }
  }
  return counts;
}

// Deletes envy's files for undeclared platforms, launchers too; with `prune`, any no
// product names -- the .bat a Windows product had before the shim among them.
// Returns product files removed.
// Case-blind: NTFS's 'TOOL.EXE' is tool's.
size_t remove_stale_scripts(fs::path const &bin_dir,
                            std::vector<product_info> const &products,
                            std::vector<platform_id> const &platforms,
                            bool prune) {
  auto const named{ [&](std::string_view name, platform_id plat) {
    return std::ranges::any_of(products, [&](product_info const &p) {
      return util_iequals_ascii(p.product_name, name) && p.script &&
             util_platform_matches_platform_id(p.platforms, plat);
    });
  } };

  struct stale_file {
    fs::path path;
    std::string product;  // empty for a launcher
    platform_id plat;
  };

  // Collected first: deleting entries mid-iteration can skip others.
  std::vector<stale_file> const stale{ [&] {
    std::vector<stale_file> found;
    std::error_code ec;
    for (fs::directory_iterator it{ bin_dir, ec }, end; !ec && it != end;
         it.increment(ec)) {
      std::string const name{ it->path().filename().string() };
      std::error_code type_ec;  // symlink_status: a user's link to a script is not envy's
      if (it->symlink_status(type_ec).type() != fs::file_type::regular) { continue; }
      if (name.starts_with(kAsidePrefix)) {  // move_aside's, once nothing runs it
        drop_aside(it->path());
        continue;
      }
      if (name.starts_with(kUtilTempPrefix)) { continue; }  // another writer's, mid-write

      auto const ends_with{ [&](std::string_view ext) {
        return name.size() > ext.size() &&
               util_iequals_ascii(
                   std::string_view{ name }.substr(name.size() - ext.size()),
                   ext);
      } };
      bool const exe{ ends_with(".exe") };
      bool const bat{ ends_with(".bat") };  // a launcher, or a product's pre-shim script
      platform_id const plat{ exe || bat ? platform_id::WINDOWS : platform_id::POSIX };
      std::string const product{ exe || bat ? name.substr(0, name.size() - 4) : name };
      bool const launcher{ !exe && util_iequals_ascii(product, "envy") };
      bool const stale{ !declares(platforms, plat) ||
                        (prune && !launcher && (bat || !named(product, plat))) };
      if (stale && bootstrap_is_envy_managed(it->path())) {
        found.push_back({ it->path(), launcher ? std::string{} : product, plat });
      }
    }
    if (ec) {
      tui::warn("Failed to iterate bin directory %s: %s",
                bin_dir.string().c_str(),
                ec.message().c_str());
    }
    return found;
  }() };

  size_t removed{ 0 };
  for (auto const &f : stale) {
    std::error_code ec;
    fs::remove(f.path, ec);
    if (auto const aside{ ec ? move_aside(f.path) : std::nullopt }) {  // running
      drop_aside(*aside);
      ec.clear();
    }
    if (ec) {
      tui::warn("Failed to remove obsolete script %s: %s",
                f.path.string().c_str(),
                ec.message().c_str());
    } else if (f.product.empty()) {
      tui::info("Removed %s: its platform is not in '@envy platforms'",
                f.path.string().c_str());
    } else {
      ++removed;
      tui::debug("Removed obsolete product script: %s", f.path.string().c_str());
      ENVY_TRACE(deploy_script,
                 "",
                 .product = f.product,
                 .platform = f.plat == platform_id::WINDOWS ? "windows" : "posix",
                 .action = "removed");
    }
  }
  return removed;
}

}  // namespace

std::vector<platform_id> deploy_platforms(envy_meta const &meta) {
  if (!meta.platforms) {
    throw_runtime_error(
        { "manifest lacks '@envy platforms'; declare the OSs its bin dir "
          "serves: '-- @envy platforms \"all\"' (or \"posix\", "
          "\"windows\")" });
  }
  if (auto platforms{ util_parse_platforms(*meta.platforms) }) { return *platforms; }
  throw_runtime_error(
      { "'@envy platforms' must be \"posix\", \"windows\" or \"all\", "
        "got: '",
        *meta.platforms,
        "'" });
}

void deploy_prepare_bin_dir(std::filesystem::path const &bin_dir,
                            std::filesystem::path const &manifest_path,
                            envy_meta const &meta) {
  std::error_code ec;
  fs::create_directories(bin_dir, ec);
  if (ec) {
    throw_runtime_error(
        { "failed to create bin directory ", bin_dir, ": ", ec.message() });
  }
  deploy_verify_bin_dir(bin_dir, manifest_path, meta);
}

void deploy_finalize(std::filesystem::path const &bin_dir,
                     std::vector<product_info> const &products,
                     std::vector<platform_id> const &platforms,
                     std::filesystem::path const &manifest_path,
                     envy_meta const &meta,
                     bool prune) {
  // The launcher stamped below hands the binary options only its own generation accepts,
  // and it execs whatever the manifest pins -- so stamping from a build the manifest does
  // not name leaves every './bin/envy' failing on an unrecognized option. Reachable only
  // where re-exec is skipped: a dev build, or ENVY_NO_REEXEC.
  if (meta.version && *meta.version != reexec_self_version()) {
    // No 'envy use <self>' suggestion: self is a dev build in the case that reaches here.
    tui::warn(
        "deploy: bin scripts stamped from envy %s, but %s pins %s -- './bin/envy' "
        "execs %s, which can reject options these scripts pass. Retarget the pin "
        "with 'envy use', or restamp with 'envy install --sync-only' as the pinned "
        "release",
        std::string{ reexec_self_version() }.c_str(),
        manifest_path.filename().string().c_str(),
        meta.version->c_str(),
        meta.version->c_str());
  }

  for (auto const plat : platforms) {
    if (write_launcher(bin_dir, plat)) { tui::info("Updated bootstrap script"); }
  }

  auto const counts{ write_product_scripts(bin_dir, products, platforms) };
  // Deletions last, so a refusal above (a user's launcher) deletes nothing.
  size_t const removed{ remove_stale_scripts(bin_dir, products, platforms, prune) };

  if (counts.created > 0 || counts.updated > 0 || removed > 0) {
    tui::info(
        "deploy: %zu product script(s) (%zu created, %zu updated, %zu unchanged, %zu "
        "removed)",
        counts.created + counts.updated + counts.unchanged,
        counts.created,
        counts.updated,
        counts.unchanged,
        removed);
  }
  if (!counts.shim.empty()) { warn_if_git_ignores(counts.shim); }  // one probe, if any
}

std::vector<product_info> deploy_bin_entries(std::vector<product_info> provided,
                                             manifest const &m) {
  // One entry per name, for every platform any of its providers serves with a script.
  std::vector<product_info> products;
  for (auto &p : provided) {
    auto const same{
      std::ranges::find(products, p.product_name, &product_info::product_name)
    };
    if (same == products.end()) {
      products.push_back(std::move(p));
    } else if (p.script && !same->script) {
      *same = std::move(p);
    } else if (p.script && (p.platforms.empty() || same->platforms.empty())) {
      same->platforms.clear();
    } else if (p.script) {
      same->platforms.insert(same->platforms.end(),
                             p.platforms.begin(),
                             p.platforms.end());
    }
  }

  // Everywhere: off its platforms a command's entry runs nothing, rather than not exist
  // for a hook or build script that calls it on every OS.
  for (auto const &c : m.commands) {
    auto const same{ std::ranges::find(products, c.name, &product_info::product_name) };
    if (same == products.end()) {
      products.push_back({ .product_name = c.name,
                           .value = std::string{},
                           .provider_canonical = {},
                           .type = pkg_type::USER_MANAGED,
                           .pkg_path = {},
                           .script = true,
                           .platforms = {} });
    } else {
      same->script = true;
      same->platforms.clear();
    }
  }

  // NTFS and APFS hold one file for two names differing by case alone: which runs would
  // turn on the host and on which was written first.
  auto const platforms{ deploy_platforms(m.meta) };
  auto const what{ [&](product_info const &e) {
    return m.find_command(e.product_name)
               ? "COMMANDS[\"" + e.product_name + "\"]"
               : "product '" + e.product_name + "' of " + e.provider_canonical;
  } };
  for (auto a{ products.begin() }; a != products.end(); ++a) {
    for (auto b{ std::next(a) }; a->script && b != products.end(); ++b) {
      if (b->script && a->product_name != b->product_name &&
          util_iequals_ascii(a->product_name, b->product_name) &&
          std::ranges::any_of(platforms, [&](platform_id p) {
            return util_platform_matches_platform_id(a->platforms, p) &&
                   util_platform_matches_platform_id(b->platforms, p);
          })) {
        throw_runtime_error({ "deploy: ",
                              what(*a),
                              " and ",
                              what(*b),
                              " differ only by case, but Windows and macOS give them "
                              "one bin-dir file" });
      }
    }
  }

  // '@envy bin "."' puts the entries beside the manifest, which none may replace.
  std::string const leaf{ util_path_to_utf8(m.manifest_path.filename()) };
  fs::path const same_name{ m.manifest_path.parent_path() / m.meta.bin.value_or("") /
                            leaf };
  if (util_iequals_ascii(util_path_to_utf8(same_name.lexically_normal()),
                         util_path_to_utf8(m.manifest_path.lexically_normal()))) {
    for (auto const &e : products) {
      for (auto const plat : platforms) {
        if (e.script && util_platform_matches_platform_id(e.platforms, plat) &&
            util_iequals_ascii(product_file_name(e.product_name, plat), leaf)) {
          throw_runtime_error(
              { "deploy: ", what(e), " would overwrite the manifest ", m.manifest_path });
        }
      }
    }
  }
  return products;
}

bool deploy_active(envy_meta const &meta) {
  return meta.platforms && util_parse_platforms(*meta.platforms) &&
         (!meta.version || *meta.version == reexec_self_version());
}

bool deploy_launcher_finds_manifest(fs::path const &bin_dir) {
  std::error_code ec;
  for (fs::path d{ bin_dir }; !d.empty(); d = d.parent_path()) {
    if (fs::is_regular_file(d / "envy.lua", ec)) { return true; }
    if (fs::is_directory(d / ".git", ec) || d == d.parent_path()) { return false; }
  }
  return false;
}

void deploy_refresh(engine const &eng) {
  manifest const *const m{ eng.get_manifest() };
  if (!m || !deploy_active(m->meta)) { return; }
  try {  // a tool or query still runs; install reports what this couldn't write
    fs::path const bin_dir{ m->manifest_path.parent_path() / *m->meta.bin };
    auto const products{ deploy_bin_entries(eng.collect_all_products(), *m) };
    struct script {
      fs::path file;
      std::string product;  // empty: the launcher
      platform_id plat;
    };
    auto const platforms{ *util_parse_platforms(*m->meta.platforms) };  // deploy_active
    auto const missing{ [&] {
      std::vector<script> out;
      auto const absent{ [](fs::path const &f) {
        std::error_code ec;
        return !fs::exists(f, ec) && !ec;
      } };
      for (auto const plat : platforms) {
        if (auto f{ bootstrap_script_path(bin_dir, plat) }; absent(f)) {
          out.push_back({ std::move(f), {}, plat });
        }
        for (auto const &p : products) {
          if (!p.script || !util_platform_matches_platform_id(p.platforms, plat)) {
            continue;
          }
          if (auto f{ product_script_path(bin_dir, p.product_name, plat) }; absent(f)) {
            out.push_back({ std::move(f), p.product_name, plat });
          }
        }
      }
      return out;
    }() };
    if (missing.empty()) { return; }

    deploy_prepare_bin_dir(bin_dir, m->manifest_path, m->meta);
    for (auto const &[file, product, plat] : missing) {
      if (product.empty()) {
        write_launcher(bin_dir, plat);
      } else {
        write_product_file(file, deploy_stamp_product_script(product, plat), plat);
      }
      tui::debug("deploy: created %s", file.string().c_str());
    }
  } catch (std::exception const &e) { tui::warn("bin dir not updated: %s", e.what()); }
}

}  // namespace envy
