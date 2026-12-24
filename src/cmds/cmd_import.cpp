#include "cmd_import.h"

#include "cache.h"
#include "engine.h"
#include "manifest.h"
#include "package_depot.h"
#include "parallel.h"
#include "phases/phase_import.h"
#include "pkg_cfg.h"
#include "reexec.h"
#include "self_deploy.h"
#include "tui.h"
#include "tui_actions.h"
#include "util.h"

#include "cli_parse.h"

#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace envy {

namespace {

bool is_hex_char(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

struct import_result {
  std::string identity;
  std::filesystem::path pkg_path;
  bool was_cached;
  bool is_fetch_only;
};

import_result import_one_archive(cache &c,
                                 std::filesystem::path const &archive_path,
                                 tui::section_handle section = tui::kInvalidSection) {
  std::string filename{ archive_path.filename().string() };

  std::string_view stem{ filename };
  if (stem.size() > 8 && stem.substr(stem.size() - 8) == ".tar.zst") {
    stem = stem.substr(0, stem.size() - 8);
  } else {
    throw_runtime_error({ "import: archive must have .tar.zst extension" });
  }

  auto const parsed{ util_parse_archive_filename(stem) };
  if (!parsed) {
    throw_runtime_error(
        { "import: invalid archive filename, expected "
          "<namespace>.<name>[~<label>]@<revision>-<platform>-<arch>-blake3-<hash_prefix>"
          ".tar.zst" });
  }

  std::string const label{ "[" + parsed->identity + "]" };

  auto result{ c.ensure_pkg(
      parsed->identity,
      parsed->label,
      parsed->platform,
      parsed->arch,
      parsed->hash_prefix,
      tui_actions::lock_wait_spinner(section, parsed->identity, parsed->identity)) };

  if (!result.lock) {
    if (section) {
      tui::section_set_outcome(
          section,
          tui::section_frame{ .label = label,
                              .content = tui::static_text_data{ .text = "cached" } });
    }
    return { parsed->identity, result.pkg_path, true, false };
  }

  auto const imported{ depot_import_archive(archive_path,
                                            *result.lock,
                                            section,
                                            parsed->identity,
                                            archive_path.filename().string()) };

  if (imported == depot_import::PKG) {
    result.lock->mark_install_complete();
    if (section) {
      tui::section_set_outcome(
          section,
          tui::section_frame{ .label = label,
                              .content = tui::static_text_data{ .text = "imported" } });
    }
    return { parsed->identity, result.pkg_path, false, false };
  }

  if (imported == depot_import::FETCH) {
    result.lock->mark_fetch_complete();
    if (section) {
      tui::section_set_outcome(section,
                               tui::section_frame{ .label = label,
                                                   .content = tui::static_text_data{
                                                       .text = "imported (fetch)" } });
    }
    return { parsed->identity, result.entry_path, false, true };
  }

  throw_runtime_error({ "import: archive did not populate pkg/ or fetch/ directories" });
}

// Parse a checksums file (<64hex>  <path-or-url> per line).
// Returns entries with sha256 + url.
std::vector<depot_entry> parse_checksums_file(std::filesystem::path const &path) {
  std::vector<depot_entry> entries;

  std::ifstream in{ path };
  if (!in) { throw_runtime_error({ "import: cannot open checksums file: ", path }); }

  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') { line.pop_back(); }
    if (line.empty() || line[0] == '#') { continue; }

    // Require SHA256 prefix: 64 hex chars + two spaces
    if (line.size() <= 66 || line[64] != ' ' || line[65] != ' ') {
      tui::warn("import: skipping non-checksums line: %s", line.c_str());
      continue;
    }

    bool all_hex{ true };
    for (size_t i{ 0 }; i < 64; ++i) {
      if (!is_hex_char(line[i])) {
        all_hex = false;
        break;
      }
    }
    if (!all_hex) {
      tui::warn("import: skipping non-checksums line: %s", line.c_str());
      continue;
    }

    std::string hash{ line.substr(0, 64) };
    for (auto &c : hash) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    std::string url{ line.substr(66) };

    entries.push_back(depot_entry{ std::move(url), std::move(hash) });
  }

  return entries;
}

// Parse a checksums file into a filename → sha256 map.
std::unordered_map<std::string, std::string> parse_checksums_map(
    std::filesystem::path const &path) {
  auto const entries{ parse_checksums_file(path) };
  std::unordered_map<std::string, std::string> result;
  for (auto const &e : entries) {
    // Extract filename from URL/path
    std::string_view sv{ e.url };
    auto const slash{ sv.rfind('/') };
    std::string_view filename{ slash != std::string_view::npos ? sv.substr(slash + 1)
                                                               : sv };
    if (e.sha256) { result.try_emplace(std::string(filename), *e.sha256); }
  }
  return result;
}

// Throws unless the checksums file lists every archive's hash: a user who names one means
// it to vouch for everything imported.
void verify_archives(std::vector<std::filesystem::path> const &archives,
                     std::filesystem::path const &checksums_path) {
  constexpr unsigned kMaxVerifications{ 8 };
  auto const checksums{ parse_checksums_map(checksums_path) };
  std::vector<std::string> problems(archives.size());  // so one bad archive hides no other
  parallel_for(archives.size(), kMaxVerifications, [&](std::size_t i) {
    auto const filename{ archives[i].filename().string() };
    auto const listed{ checksums.find(filename) };
    if (listed == checksums.end()) {
      problems[i] = "--checksums lists no SHA256 for " + filename;
      return;
    }
    auto const section{ tui::section_create() };
    auto const hash{
      tui_actions::sha256_tracked(archives[i], section, "import", "verifying")
    };
    tui::section_delete(section);
    if (auto const actual{ util_bytes_to_hex(hash.data(), hash.size()) };
        actual != listed->second) {
      problems[i] = "SHA256 mismatch for " + filename + " (expected " + listed->second +
                    ", got " + actual + ")";
    }
  });
  std::erase(problems, std::string{});
  if (!problems.empty()) {
    throw_runtime_error({ "import: ", util_join(problems, "\n  ") });
  }
}

}  // namespace

cli_cmd &cmd_import::register_cli(cli_cmd &app, cfg &c) {
  auto &sub{ app.sub("import", "Import package archive into cache") };
  sub.pos("archive", c.archive_path, "Path to .tar.zst or .txt manifest").check_file();
  sub.opt("--dir", c.dir, "Directory of .tar.zst archives to import").check_dir();
  sub.opt("--manifest", c.manifest_path, "Path to envy.lua manifest");
  sub.opt("--checksums", c.checksums_path, "Path to checksums .txt file").check_file();
  sub.finalize(
      [](void *p) -> char const * {
        auto const &sel{ *static_cast<cfg *>(p) };
        bool const has_archive{ !sel.archive_path.empty() };
        if (has_archive && sel.dir) { return "Cannot specify both archive and --dir"; }
        if (!has_archive && !sel.dir) {
          return "Must specify either archive/manifest or --dir";
        }
        if (sel.checksums_path && sel.archive_path.extension() == ".txt") {
          return "--checksums does not apply to a depot manifest: each line has its own";
        }
        return nullptr;
      },
      &c);
  return sub;
}

cmd_import::cmd_import(cfg cfg, std::optional<std::filesystem::path> const &cli_cache_root)
    : cfg_{ std::move(cfg) }, cli_cache_root_{ cli_cache_root } {}

void cmd_import::execute() {
  if (!cfg_.dir) {
    // Positional arg mode: detect by extension
    auto const ext{ cfg_.archive_path.extension().string() };

    if (ext == ".txt") {
      // Depot manifest import — build index from file, let engine handle everything
      auto const [m, c]{ cmd_startup_load("import",
                                          cfg_.manifest_path,
                                          cli_cache_root_,
                                          false,
                                          cfg_.project_dir,
                                          cmd_load::MUTATE) };

      auto const data{ util_load_file(cfg_.archive_path) };
      std::string contents(reinterpret_cast<char const *>(data.data()), data.size());

      auto depot{ package_depot_index::build_from_contents({ contents }) };
      if (depot.empty()) {
        tui::warn("import: no valid entries in %s", cfg_.archive_path.string().c_str());
        return;
      }

      engine eng{ *c, m.get() };
      eng.set_depot_index(std::move(depot));

      eng.run_full({ m->packages.begin(), m->packages.end() });
      return;
    }

    if (ext == ".zst") {  // one archive: no manifest to load, but the project's cache
      if (cfg_.checksums_path) {
        verify_archives({ cfg_.archive_path }, *cfg_.checksums_path);
      }
      auto const section{ tui::section_create() };
      auto const resolved{ resolve_cache_root(
          cmd_cache_request(cli_cache_root_, cfg_.project_dir, cfg_.manifest_path)) };
      auto const c{ self_deploy::ensure(resolved.root, resolved.mode) };
      auto result{ import_one_archive(*c, cfg_.archive_path, section) };
      tui::section_commit(section);  // the outcome row belongs above the path it produced
      if (result.is_fetch_only) {
        tui::print_stdout("fetch-only import: %s\n", result.pkg_path.string().c_str());
      } else {
        tui::print_stdout("%s\n", result.pkg_path.string().c_str());
      }
      return;
    }

    throw_runtime_error(
        { "import: unrecognized file extension '",
          ext,
          "' (expected .tar.zst for archives or .txt for depot manifests)" });
  }

  // Directory import — build depot index from directory, let engine handle everything
  auto const [m, c]{ cmd_startup_load("import",
                                      cfg_.manifest_path,
                                      cli_cache_root_,
                                      false,
                                      cfg_.project_dir,
                                      cmd_load::MUTATE) };

  auto depot{ package_depot_index::build_from_directory(*cfg_.dir) };

  if (depot.empty()) {
    tui::warn("import: no .tar.zst files found in %s", cfg_.dir->string().c_str());
    return;
  }
  if (cfg_.checksums_path) { verify_archives(depot.archives(), *cfg_.checksums_path); }

  engine eng{ *c, m.get() };
  eng.set_depot_index(std::move(depot));

  eng.run_full({ m->packages.begin(), m->packages.end() });
}

}  // namespace envy
