#include "lua_envy_fetch.h"

#include "fetch.h"
#include "lua_phase_context.h"
#include "phases/phase_fetch.h"
#include "pkg.h"
#include "sha256.h"
#include "sol_util.h"
#include "tui.h"
#include "tui_actions.h"
#include "uri.h"
#include "util.h"

#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_set>
#include <variant>
#include <vector>

namespace envy {
namespace {

// Parse envy.fetch() url_or_spec argument
std::pair<std::vector<fetch_entry>, bool> parse_fetch_args(sol::object const &arg) {
  if (arg.is<std::string>()) { return { { { .source = arg.as<std::string>() } }, false }; }
  if (!arg.is<sol::table>()) {
    throw_runtime_error({ "envy.fetch: argument must be string or table" });
  }

  sol::table const tbl{ arg.as<sol::table>() };
  sol::object const first_elem{ tbl[1] };
  if (first_elem.get_type() == sol::type::lua_nil) {
    return { { fetch_entry_parse(tbl, "envy.fetch") }, false };
  }

  std::vector<fetch_entry> items;
  if (first_elem.is<std::string>()) {
    for (auto const &[key, value] : tbl) {
      if (!value.is<std::string>()) {
        throw_runtime_error({ "envy.fetch: array elements must be strings" });
      }
      items.push_back({ .source = value.as<std::string>() });
    }
  } else if (first_elem.is<sol::table>()) {
    for (auto const &[key, value] : tbl) {
      if (!value.is<sol::table>()) {
        throw_runtime_error({ "envy.fetch: array elements must be tables" });
      }
      items.push_back(fetch_entry_parse(value.as<sol::table>(), "envy.fetch"));
    }
  } else {
    throw_runtime_error({ "envy.fetch: invalid array element type" });
  }
  return { std::move(items), true };
}

struct commit_entry {
  std::string filename;
  std::string sha256;  // empty = no verification
};

// Parse envy.commit_fetch() arguments
std::vector<commit_entry> parse_commit_fetch_args(sol::object const &arg) {
  std::vector<commit_entry> entries;

  if (arg.is<std::string>()) {
    entries.push_back({ arg.as<std::string>(), "" });
  } else if (arg.is<sol::table>()) {
    sol::table tbl{ arg.as<sol::table>() };
    sol::object first_elem{ tbl[1] };

    if (first_elem.get_type() == sol::type::lua_nil) {
      // Single table: {filename="...", sha256="..."}
      std::string filename{
        sol_util_get_required<std::string>(tbl, "filename", "envy.commit_fetch")
      };
      auto sha256{
        sol_util_get_optional<std::string>(tbl, "sha256", "envy.commit_fetch")
      };
      entries.push_back({ filename, sha256.value_or("") });
    } else if (first_elem.is<std::string>()) {
      // Array of strings: {"file1", "file2"}
      for (auto const &[key, value] : tbl) {
        if (!value.is<std::string>()) {
          throw_runtime_error({ "envy.commit_fetch: array elements must be strings" });
        }
        entries.push_back({ value.as<std::string>(), "" });
      }
    } else if (first_elem.is<sol::table>()) {
      // Array of tables: {{filename="...", sha256="..."}, {...}}
      for (auto const &[key, value] : tbl) {
        if (!value.is<sol::table>()) {
          throw_runtime_error({ "envy.commit_fetch: array elements must be tables" });
        }
        sol::table item_tbl{ value.as<sol::table>() };
        std::string filename{ sol_util_get_required<std::string>(
            item_tbl,
            "filename",
            "envy.commit_fetch array element") };
        auto sha256{
          sol_util_get_optional<std::string>(item_tbl, "sha256", "envy.commit_fetch")
        };
        entries.push_back({ filename, sha256.value_or("") });
      }
    } else {
      throw_runtime_error({ "envy.commit_fetch: invalid array element type" });
    }
  } else {
    throw_runtime_error({ "envy.commit_fetch: argument must be string or table" });
  }

  return entries;
}

void commit_files(std::vector<commit_entry> const &entries,
                  std::filesystem::path const &tmp_dir,
                  std::filesystem::path const &fetch_dir,
                  pkg const *p) {
  std::vector<std::string> errors;
  std::string const identity{ p ? p->cfg->identity : std::string{} };

  for (auto const &entry : entries) {
    auto const name{ std::filesystem::path{ entry.filename }.lexically_normal() };
    if (name.empty() || name == "." || name.has_root_path() || *name.begin() == "..") {
      errors.push_back("'" + entry.filename + "' must name a file inside tmp_dir");
      continue;
    }

    std::filesystem::path const src{ tmp_dir / name };
    std::filesystem::path const dest{ fetch_dir / name };

    if (!std::filesystem::exists(src)) {
      errors.push_back(entry.filename + ": file not found in tmp directory");
      continue;
    }

    // The rename below needs every open handle on the file to share delete.
    try {
      tui_actions::await_release_tracked(src,
                                         p ? p->tui_section : tui::kInvalidSection,
                                         identity);
    } catch (std::exception const &e) {
      errors.push_back(e.what());
      continue;
    }

    if (!entry.sha256.empty()) {
      try {
        tui::debug("envy.commit_fetch: verifying SHA256 for %s", entry.filename.c_str());
        sha256_verify(entry.sha256, sha256(src));
      } catch (std::exception const &e) {
        errors.push_back(entry.filename + ": " + e.what());
        continue;
      }
    }

    try {
      std::filesystem::create_directories(dest.parent_path());
      std::filesystem::rename(src, dest);
      tui::debug("envy.commit_fetch: moved %s to fetch_dir", entry.filename.c_str());
    } catch (std::exception const &e) {
      errors.push_back(entry.filename + ": failed to move: " + e.what());
    }
  }

  if (!errors.empty()) {
    // Kept to one line because the Lua error report shows only a message's first line.
    std::string message{ "envy.commit_fetch failed: " };
    for (std::size_t i{ 0 }; i < errors.size(); ++i) {
      message += (i ? "; " : "") + errors[i];
    }
    throw_runtime_error({ message });
  }
}

}  // namespace

void lua_envy_fetch_install(sol::table &envy_table) {
  // envy.fetch(source_or_spec, opts) - Download files with explicit destination
  envy_table["fetch"] =
      [](sol::object arg, sol::table opts, sol::this_state L) -> sol::object {
    sol::state_view lua{ L };

    // dest is required
    std::string dest_str{ sol_util_get_required<std::string>(opts, "dest", "envy.fetch") };
    std::filesystem::path const dest_dir{ lua_phase_context_resolve(L, dest_str) };
    std::filesystem::path const source_root{ lua_phase_context_resolve(L, {}) };

    auto [items, is_array] = parse_fetch_args(arg);

    std::vector<std::string> sources, basenames;
    std::vector<fetch_request> requests;

    // Track used basenames for deduplication, lowercased: some filesystems fold case
    std::unordered_set<std::string> used_basenames;

    phase_context const *ctx{ lua_phase_context_get(L) };
    pkg *p{ ctx ? ctx->p : nullptr };

    for (auto const &item : items) {
      std::string basename;
      if (item.dest) {
        if (item.dest->empty()) {
          throw_runtime_error(
              { "envy.fetch: dest cannot be empty for source: ", item.source });
        }
        if (item.dest->find_first_of("/\\") != std::string::npos || *item.dest == ".." ||
            *item.dest == ".") {
          throw_runtime_error(
              { "envy.fetch: dest must be a plain filename (no path separators): ",
                *item.dest });
        }
        basename = *item.dest;
      } else {
        basename = uri_extract_filename(item.source);
        if (basename.empty()) {
          throw_runtime_error(
              { "envy.fetch: cannot extract filename from source: ", item.source });
        }
      }

      // Deduplicate basenames
      std::string final_basename{ basename };
      int suffix{ 2 };
      while (used_basenames.contains(util_lower_ascii(final_basename))) {
        size_t const dot_pos{ basename.find_last_of('.') };
        if (dot_pos != std::string::npos) {
          final_basename = basename.substr(0, dot_pos) + "-" + std::to_string(suffix) +
                           basename.substr(dot_pos);
        } else {
          final_basename = basename + "-" + std::to_string(suffix);
        }
        ++suffix;
      }
      used_basenames.insert(util_lower_ascii(final_basename));
      basenames.push_back(final_basename);
      sources.push_back(item.source);

      std::filesystem::path const file_dest{ dest_dir / final_basename };
      requests.push_back(url_to_fetch_request(item, file_dest, "envy.fetch", source_root));
    }

    tui::debug("envy.fetch: downloading %zu file(s) to %s",
               sources.size(),
               dest_dir.string().c_str());

    // Every download in the process reports through this one tracker, whatever the
    // count or scheme (see tui_actions::fetch_all_progress_tracker).
    std::optional<tui_actions::fetch_all_progress_tracker> tracker;
    if (p && p->tui_section) {
      tracker.emplace(p->tui_section, p->cfg->identity, basenames, "fetch");
      for (size_t i{ 0 }; i < requests.size(); ++i) {
        auto cb{ tracker->make_callback(i) };
        envy::visit([&](auto &rq) { rq.progress = std::move(cb); }, requests[i]);
      }
    }

    auto const results{ fetch(requests, p ? p->cfg->identity : std::string{}) };

    if (tracker) { tracker->finish(results); }

    // Check for errors and verify SHA256 if provided
    std::vector<std::string> errors;
    for (size_t i = 0; i < results.size(); ++i) {
      if (auto const *err{ std::get_if<std::string>(&results[i]) }) {
        errors.push_back(sources[i] + ": " + *err);
      } else if (items[i].sha256) {
        // Verify SHA256 if specified
        std::filesystem::path const file_path{ dest_dir / basenames[i] };
        try {
          sha256_verify(*items[i].sha256, sha256(file_path));
        } catch (std::exception const &e) {
          errors.push_back(sources[i] + ": " + e.what());
        }
      }
    }

    if (!errors.empty()) {
      std::ostringstream oss;
      oss << "envy.fetch failed:\n";
      for (auto const &err : errors) { oss << "  " << err << "\n"; }
      throw_runtime_error({ oss.str() });
    }

    // Return basename(s) to Lua
    if (is_array || sources.size() > 1) {
      sol::table result{ lua.create_table(static_cast<int>(basenames.size()), 0) };
      for (size_t i = 0; i < basenames.size(); ++i) { result[i + 1] = basenames[i]; }
      return result;
    } else {
      return sol::make_object(lua, basenames[0]);
    }
  };

  // envy.commit_fetch(files) - Atomically move verified files from tmp_dir to fetch_dir
  envy_table["commit_fetch"] = [](sol::object arg, sol::this_state L) {
    phase_context const *ctx{ lua_phase_context_get(L) };
    if (!ctx || !ctx->lock) {
      throw_runtime_error(
          { "envy.commit_fetch: can only be called from FETCH phase with cache lock "
            "active" });
    }
    commit_files(parse_commit_fetch_args(arg),
                 ctx->lock->tmp_dir(),
                 ctx->lock->fetch_dir(),
                 ctx->p);
  };

  // envy.verify_hash(file_path, expected_sha256) - Verify file hash
  envy_table["verify_hash"] = [](std::string_view file_path_str,
                                 std::string const &expected_sha256,
                                 sol::this_state L) -> bool {
    std::filesystem::path const file_path{ lua_phase_context_resolve(L, file_path_str) };

    if (!std::filesystem::exists(file_path)) {
      throw_runtime_error({ "envy.verify_hash: file not found: ", file_path });
    }

    try {
      sha256_verify(expected_sha256, sha256(file_path));
      return true;
    } catch (std::exception const &) { return false; }
  };
}

}  // namespace envy
