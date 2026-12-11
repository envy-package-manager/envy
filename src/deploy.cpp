#include "deploy.h"

#include "util.h"

#include "bootstrap.h"
#include "embedded_init_resources.h"
#include "embedded_shim.h"
#include "engine.h"
#include "manifest.h"
#include "platform.h"
#include "reexec.h"
#include "trace.h"
#include "tui.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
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

fs::path product_script_path(fs::path const &bin_dir,
                             std::string_view product_name,
                             platform_id platform) {
  return (platform == platform_id::WINDOWS)
             ? bin_dir / (std::string(product_name) + ".exe")
             : bin_dir / product_name;
}

constexpr size_t kShimStampEnd{ 0x3C };  // e_lfanew: "MZ", then the stamp line

// A POSIX script gets LF and +x; the shim's bytes are written as they are, unless the
// file is that shim already (deploy_shim_current).
script_write write_product_file(fs::path const &path,
                                std::string content,
                                platform_id platform) {
  if (platform != platform_id::WINDOWS) {
    return util_write_script(path, std::move(content), platform);
  }
  bool const current{ [&] {  // closed before the write: Windows can't replace an open file
    std::array<char, kShimStampEnd> head{};
    std::ifstream in{ path, std::ios::binary };
    in.read(head.data(), head.size());
    return deploy_shim_current({ head.data(), static_cast<size_t>(in.gcount()) }, content);
  }() };
  return current ? script_write::UNCHANGED
                 : util_write_if_changed(path, content, util_file_mode::DEFAULT);
}

}  // namespace

bool deploy_shim_current(std::string_view on_disk, std::string_view shim) {
  return shim.size() >= kShimStampEnd &&
         on_disk.substr(0, kShimStampEnd) == shim.substr(0, kShimStampEnd);
}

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
};

// The bin dir is envy's: a product's script path is written whatever holds it.
script_counts write_product_scripts(fs::path const &bin_dir,
                                    std::vector<product_info> const &products,
                                    std::vector<platform_id> const &platforms) {
  std::string const templates[]{ get_product_script_template(platform_id::POSIX),
                                 get_product_script_template(platform_id::WINDOWS) };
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

// Deletes envy's files for undeclared platforms, launchers too; with `deploy && prune`,
// any no product names -- the .bat a Windows product had before the shim among them.
// Returns product files removed.
// Case-blind: NTFS's 'TOOL.EXE' is tool's.
size_t remove_stale_scripts(fs::path const &bin_dir,
                            std::vector<product_info> const &products,
                            std::vector<platform_id> const &platforms,
                            bool deploy,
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
      if (it->symlink_status(type_ec).type() != fs::file_type::regular ||
          name.starts_with(kUtilTempPrefix)) {
        continue;
      }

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
                        (deploy && prune && !launcher && (bat || !named(product, plat))) };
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
    if (bootstrap_write_script(bin_dir, plat)) { tui::info("Updated bootstrap script"); }
  }

  bool const deploy{ meta.deploy.value_or(false) };
  auto const counts{ deploy ? write_product_scripts(bin_dir, products, platforms)
                            : script_counts{} };
  // Deletions last, so a refusal above (a user's launcher) deletes nothing.
  size_t const removed{
    remove_stale_scripts(bin_dir, products, platforms, deploy, prune)
  };

  if (deploy && (counts.created > 0 || counts.updated > 0 || removed > 0)) {
    tui::info(
        "deploy: %zu product script(s) (%zu created, %zu updated, %zu unchanged, %zu "
        "removed)",
        counts.created + counts.updated + counts.unchanged,
        counts.created,
        counts.updated,
        counts.unchanged,
        removed);
  }
}

bool deploy_active(envy_meta const &meta) {
  return meta.deploy.value_or(false) && meta.platforms &&
         util_parse_platforms(*meta.platforms) &&
         (!meta.version || *meta.version == reexec_self_version());
}

void deploy_refresh(engine const &eng) {
  manifest const *const m{ eng.get_manifest() };
  if (!m || !deploy_active(m->meta)) { return; }
  fs::path const bin_dir{ m->manifest_path.parent_path() / *m->meta.bin };
  auto const products{ eng.collect_all_products() };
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

  try {  // a tool or query still runs; install reports what this couldn't write
    deploy_prepare_bin_dir(bin_dir, m->manifest_path, m->meta);
    for (auto const &[file, product, plat] : missing) {
      if (product.empty()) {
        bootstrap_write_script(bin_dir, plat);
      } else {
        write_product_file(file, deploy_stamp_product_script(product, plat), plat);
      }
      tui::debug("deploy: created %s", file.string().c_str());
    }
  } catch (std::exception const &e) { tui::warn("bin dir not updated: %s", e.what()); }
}

}  // namespace envy
