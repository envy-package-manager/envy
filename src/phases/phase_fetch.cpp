#include "phase_fetch.h"

#include "cache.h"
#include "engine.h"
#include "fetch.h"
#include "fetch_git.h"
#include "lua_ctx/lua_phase_context.h"
#include "lua_envy.h"
#include "lua_error_formatter.h"
#include "pkg.h"
#include "pkg_cfg.h"
#include "sha256.h"
#include "sol_util.h"
#include "trace.h"
#include "tree_hash.h"
#include "tui.h"
#include "tui_actions.h"
#include "uri.h"
#include "util.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace envy {

namespace {

constexpr std::string_view kFetchEntryKeys[]{ "dest",   "post_data", "ref",
                                              "sha256", "source",    "submodules" };

// fetch() calls it from its workers, one at a time, while the owning thread waits on
// that fetch: the Lua state is borrowed, never shared.
git_submodule_pred lua_submodule_pred(sol::protected_function fn,
                                      std::string_view context) {
  // Shared, so copying a request never touches the Lua registry off the owning thread.
  return [fn = std::make_shared<sol::protected_function>(std::move(fn)),
          context = std::string{ context }](git_submodule_info const &sm) {
    sol::state_view lua{ fn->lua_state() };
    sol::protected_function_result const result{ (*fn)(lua.create_table_with("name",
                                                                             sm.name,
                                                                             "path",
                                                                             sm.path,
                                                                             "url",
                                                                             sm.url,
                                                                             "sha",
                                                                             sm.sha)) };
    if (!result.valid()) {
      sol::error err = result;
      throw_runtime_error(
          { context, ": submodules function failed on '", sm.path, "': ", err.what() });
    }
    sol::object const keep{ result };
    if (keep.get_type() != sol::type::boolean) {
      throw_runtime_error({ context,
                            ": submodules function must return a boolean for '",
                            sm.path,
                            "' (got ",
                            sol::type_name(lua, keep.get_type()),
                            ")" });
    }
    return keep.as<bool>();
  };
}

// A function is a predicate; anything else reads as it does on every git entry.
std::optional<git_submodule_select> parse_submodules(sol::table const &tbl,
                                                     std::string_view context) {
  sol::object const value{ tbl["submodules"] };
  if (value.get_type() != sol::type::function) {
    return pkg_cfg_parse_submodules(tbl, context);
  }
  return lua_submodule_pred(value.as<sol::protected_function>(), context);
}

}  // namespace

fetch_entry fetch_entry_parse(sol::table const &tbl, std::string_view context) {
  sol_util_reject_unknown_keys(tbl, kFetchEntryKeys, context);

  sol::object const source{ tbl["source"] };
  if (!source.valid() || source.get_type() == sol::type::lua_nil) {
    throw_runtime_error(
        { context, ": fetch entry missing 'source' key; got ", sol_util_dump_table(tbl) });
  }
  if (!source.is<std::string>()) {
    throw_runtime_error({ context,
                          ": fetch entry 'source' must be a string; got ",
                          sol::type_name(tbl.lua_state(), source.get_type()) });
  }
  if (source.as<std::string>().empty()) {
    throw_runtime_error({ context, ": fetch entry 'source' cannot be empty" });
  }

  return { .source = source.as<std::string>(),
           .sha256 = sol_util_get_sha256(tbl, context),
           .ref = sol_util_get_optional<std::string>(tbl, "ref", context),
           .post_data = sol_util_get_optional<std::string>(tbl, "post_data", context),
           .dest = sol_util_get_optional<std::string>(tbl, "dest", context),
           .submodules = parse_submodules(tbl, context) };
}

namespace {

// A repository named by a relative path is `root`'s, like any other local source.
std::string anchor_git_source(std::string const &source,
                              std::optional<std::filesystem::path> const &root) {
  std::filesystem::path const repo{ source };
  return root && git_url_is_local(source) && !source.starts_with("file://") &&
                 repo.is_relative()
             ? (*root / repo).string()
             : source;
}

}  // namespace

fetch_request url_to_fetch_request(fetch_entry const &entry,
                                   std::filesystem::path const &dest,
                                   std::string const &context,
                                   std::optional<std::filesystem::path> const &file_root) {
  auto const &url{ entry.source };
  auto const &ref{ entry.ref };
  auto const &post_data{ entry.post_data };
  auto const info{ uri_classify(url) };
  bool const git{ info.scheme == uri_scheme::GIT || info.scheme == uri_scheme::GIT_HTTPS };

  if (post_data && info.scheme != uri_scheme::HTTP && info.scheme != uri_scheme::HTTPS) {
    throw_runtime_error({ "post_data only valid for HTTP/HTTPS in ", context });
  }
  if (entry.submodules && !git) {
    throw_runtime_error({ "submodules requires a git source in ", context, ": ", url });
  }
  if (ref && !git) {
    throw_runtime_error({ "ref requires a git source in ",
                          context,
                          ": ",
                          url,
                          " (did you mean ",
                          url,
                          ".git?)" });
  }
  if (entry.sha256 && git) {
    throw_runtime_error({ "sha256 cannot verify a git source in ",
                          context,
                          ": ",
                          url,
                          " (a full commit id in 'ref' pins it)" });
  }

  switch (info.scheme) {
    case uri_scheme::HTTP:
      return fetch_request_http{ .source = url,
                                 .destination = dest,
                                 .post_data = post_data };
    case uri_scheme::HTTPS:
      return fetch_request_https{ .source = url,
                                  .destination = dest,
                                  .post_data = post_data };
    case uri_scheme::FTP: return fetch_request_ftp{ .source = url, .destination = dest };
    case uri_scheme::FTPS: return fetch_request_ftps{ .source = url, .destination = dest };
    case uri_scheme::S3:
      return fetch_request_s3{ .source = url, .destination = dest };
      // TODO: region support
    case uri_scheme::LOCAL_FILE_ABSOLUTE:
    case uri_scheme::LOCAL_FILE_RELATIVE:
      return fetch_request_file{ .source = url,
                                 .destination = dest,
                                 .file_root =
                                     file_root.value_or(std::filesystem::path{}) };
    case uri_scheme::GIT:
    case uri_scheme::GIT_HTTPS:
      if (!ref.has_value() || ref->empty()) {
        throw_runtime_error({ "Git URLs require 'ref' field in ", context });
      }
      return fetch_request_git{ .source = anchor_git_source(info.canonical, file_root),
                                .destination = dest,
                                .ref = *ref,
                                .scheme = info.scheme,
                                .submodules = entry.submodules };
    default: throw std::runtime_error("Unsupported URL scheme in " + context + ": " + url);
  }
}

namespace {

// Helper to extract destination from fetch_request variant
std::filesystem::path const &get_destination(fetch_request const &req) {
  return envy::visit(
      [](auto const &r) -> std::filesystem::path const & { return r.destination; },
      req);
}

// Helper to extract source from fetch_request variant
std::string const &get_source(fetch_request const &req) {
  return envy::visit([](auto const &r) -> std::string const & { return r.source; }, req);
}

struct fetch_spec {
  fetch_request request;
  std::string sha256;
};

// Each attempt fetches into an empty fetch/. What earlier ones left waits beside it,
// however this one ends, and only a declared file that still matches its sha256 comes
// back.
void set_aside_prior_fetch(cache::scoped_entry_lock const *lock) {
  std::error_code ec;
  std::filesystem::permissions(lock->fetch_dir(),  // a verb may have made it read-only
                               std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::add,
                               ec);
  std::vector<std::filesystem::directory_entry> const left{
    std::filesystem::directory_iterator{ lock->fetch_dir() },
    std::filesystem::directory_iterator{}
  };
  for (auto const &entry : left) {
    std::filesystem::create_directories(lock->prior_fetch_dir());
    std::filesystem::rename(entry.path(),
                            lock->prior_fetch_dir() / entry.path().filename(),
                            ec);
    if (ec) { ec = tree_remove_insisting(entry.path()); }  // costs a download, no more
    if (ec) {
      throw_runtime_error({ "fetch: cannot clear ",
                            entry.path(),
                            " left by an earlier attempt: ",
                            ec.message() });
    }
  }
}

void fetch_declared(sol::object const &fetch_obj,
                    cache::scoped_entry_lock const *lock,
                    pkg *p);

void run_programmatic_fetch(sol::protected_function fetch_func,
                            cache::scoped_entry_lock *lock,
                            std::string const &identity,
                            engine &eng,
                            pkg *p) {
  tui::debug("fetch: running fetch function");

  std::filesystem::path const tmp_dir{ lock->tmp_dir() };

  // Set up Lua registry context for envy.* functions (run_dir = tmp_dir, lock for
  // commit_fetch)
  phase_context_guard ctx_guard{ &eng, p, fetch_func.lua_state(), tmp_dir, lock };

  sol::state_view lua{ fetch_func.lua_state() };
  sol::object opts{ lua.registry()[ENVY_OPTIONS_RIDX] };

  sol::protected_function_result result{ call_lua_function_with_enriched_errors(
      p,
      "FETCH",
      [&]() { return fetch_func(util_path_with_separator(tmp_dir), opts); }) };

  sol::object return_value{ result };

  if (return_value.get_type() == sol::type::none ||
      return_value.get_type() == sol::type::lua_nil) {
    // Imperative fetch: the function did its own downloading.
  } else if (return_value.is<std::string>() || return_value.is<sol::table>()) {
    fetch_declared(return_value, lock, p);
  } else {
    throw_runtime_error({ "Fetch function for ",
                          identity,
                          " must return nil, string, or table (got ",
                          sol::type_name(lua, return_value.get_type()),
                          ")" });
  }
}

fetch_spec create_fetch_spec(fetch_entry entry,
                             std::filesystem::path const &fetch_dir,
                             std::filesystem::path const &stage_dir,
                             std::optional<std::filesystem::path> const &file_root,
                             std::unordered_set<std::string> &basenames,
                             std::string const &context) {
  std::string const &url{ entry.source };
  auto &dest_name{ entry.dest };
  std::string basename;
  if (dest_name) {
    if (dest_name->empty()) {
      throw_runtime_error({ "Empty dest for URL: ", url, " in ", context });
    }
    if (dest_name->find_first_of("/\\") != std::string::npos || *dest_name == ".." ||
        *dest_name == ".") {
      throw_runtime_error({ "dest must be a plain filename (no path separators): ",
                            *dest_name,
                            " in ",
                            context });
    }
    basename = std::move(*dest_name);
  } else {
    basename = uri_extract_filename(url);
    if (basename.empty()) {
      throw_runtime_error({ "Cannot extract filename from URL: ", url, " in ", context });
    }
  }

  // Without case on every platform: where the filesystem folds it, they are one file.
  if (!basenames.insert(util_lower_ascii(basename)).second) {
    throw_runtime_error({ "Fetch filename collision: ", basename, " in ", context });
  }

  auto const info{ uri_classify(url) };

  std::filesystem::path const dest{ (info.scheme == uri_scheme::GIT ||
                                     info.scheme == uri_scheme::GIT_HTTPS)
                                        ? stage_dir / basename
                                        : fetch_dir / basename };

  return { .request = url_to_fetch_request(entry, dest, context, file_root),
           .sha256 = entry.sha256.value_or("") };
}

// Parse the fetch field from Lua into a vector of fetch_specs, a relative local source
// read from `file_root`.
std::vector<fetch_spec> parse_fetch_field(sol::object const &fetch_obj,
                                          std::filesystem::path const &fetch_dir,
                                          std::filesystem::path const &stage_dir,
                                          std::optional<std::filesystem::path> file_root,
                                          std::string const &key) {
  sol::type const fetch_type{ fetch_obj.get_type() };
  std::unordered_set<std::string> basenames;

  switch (fetch_type) {
    case sol::type::string:
      return { create_fetch_spec({ .source = fetch_obj.as<std::string>() },
                                 fetch_dir,
                                 stage_dir,
                                 file_root,
                                 basenames,
                                 key) };

    case sol::type::table: {
      std::vector<fetch_spec> specs;

      sol::table tbl{ fetch_obj.as<sol::table>() };
      std::string const what{ "spec '" + key + "': FETCH" };

      sol::object first_elem{ tbl[1] };
      sol::type first_elem_type{ first_elem.get_type() };

      auto process_table_entry{ [&](sol::table const &entry_tbl) {
        specs.push_back(create_fetch_spec(fetch_entry_parse(entry_tbl, key),
                                          fetch_dir,
                                          stage_dir,
                                          file_root,
                                          basenames,
                                          key));
      } };

      if (first_elem_type == sol::type::none || first_elem_type == sol::type::lua_nil) {
        process_table_entry(tbl);
      } else if (first_elem_type == sol::type::string) {
        size_t i{ 0 };
        for (auto const &elem : sol_util_list(tbl, what)) {
          ++i;
          if (!elem.is<std::string>()) {
            throw_runtime_error({ "Array element ", i, " must be string in ", key });
          }
          std::string url{ elem.as<std::string>() };

          specs.push_back(create_fetch_spec({ .source = std::move(url) },
                                            fetch_dir,
                                            stage_dir,
                                            file_root,
                                            basenames,
                                            key));
        }
      } else if (first_elem_type == sol::type::table) {
        size_t i{ 0 };
        for (auto const &elem_obj : sol_util_list(tbl, what)) {
          ++i;
          if (!elem_obj.is<sol::table>()) {
            throw_runtime_error({ "FETCH for ",
                                  key,
                                  ": array element [",
                                  i,
                                  "] must be a table (got ",
                                  sol::type_name(tbl.lua_state(), elem_obj.get_type()),
                                  "); each element needs a 'source' key" });
          }
          process_table_entry(elem_obj.as<sol::table>());
        }
      } else {
        throw_runtime_error({ "Invalid fetch array element type in ", key });
      }

      return specs;
    }

    default:
      throw std::runtime_error("Fetch field must be string, table, or function in " + key);
  }
}

// Move the files that still match their sha256 from `prior` into place; returns the rest.
std::vector<size_t> determine_downloads_needed(std::vector<fetch_spec> const &specs,
                                               std::filesystem::path const &prior,
                                               std::string const &identity) {
  std::vector<size_t> to_download;

  for (size_t i = 0; i < specs.size(); ++i) {
    auto const &spec{ specs[i] };
    auto const &dest{ get_destination(spec.request) };
    auto const kept{ prior / dest.filename() };

    if (std::error_code ec; !std::filesystem::is_regular_file(kept, ec)) {
      to_download.push_back(i);
      continue;
    }

    if (spec.sha256.empty()) {  // No SHA256: always re-download (no cache trust)
      tui::debug("fetch: %s has no sha — always downloads",
                 dest.filename().string().c_str());
      to_download.push_back(i);
      continue;
    }

    try {
      sha256_verify(spec.sha256, sha256(kept));
      std::filesystem::rename(kept, dest);
      tui::debug("fetch: %s cached (sha ok)", dest.filename().string().c_str());
      ENVY_TRACE(download_skipped,
                 identity,
                 .url = get_source(spec.request),
                 .reason = "cached, sha256 verified");
    } catch (std::exception const &e) {
      tui::debug("fetch: %s sha mismatch — re-downloading",
                 dest.filename().string().c_str());
      to_download.push_back(i);
    }
  }

  return to_download;
}

std::string fetch_item_label(fetch_request const &req) {
  return get_destination(req).filename().string();
}

// Execute downloads and verification for specs that need downloading.
void execute_downloads(std::vector<fetch_spec> const &specs,
                       std::vector<size_t> const &to_download_indices,
                       std::string const &key,
                       tui::section_handle section) {
  if (to_download_indices.empty()) { return; }

  tui::debug("fetch: downloading %zu file(s)", to_download_indices.size());

  std::vector<std::string> labels;
  labels.reserve(to_download_indices.size());
  for (auto idx : to_download_indices) {
    labels.push_back(fetch_item_label(specs[idx].request));
  }

  tui_actions::fetch_all_progress_tracker tracker{ section, key, labels, "fetch" };

  std::vector<fetch_request> requests;
  requests.reserve(to_download_indices.size());
  for (size_t req_slot{ 0 }; req_slot < to_download_indices.size(); ++req_slot) {
    auto idx = to_download_indices[req_slot];
    fetch_request req{ specs[idx].request };
    envy::visit([&](auto &r) { r.progress = tracker.make_callback(req_slot); }, req);
    requests.push_back(std::move(req));
  }

  auto const results{ fetch(requests, key) };

  tracker.finish(results);

  std::vector<std::string> errors;
  for (size_t i = 0; i < results.size(); ++i) {
    auto const spec_idx{ to_download_indices[i] };
    std::string url{ get_source(specs[spec_idx].request) };

    if (auto const *err{ std::get_if<std::string>(&results[i]) }) {
      errors.push_back(url + ": " + *err);
    } else {
      if (!specs[spec_idx].sha256.empty()) {
        try {
          auto const *result{ std::get_if<fetch_result>(&results[i]) };
          if (!result) { throw_runtime_error({ "Unexpected result type" }); }
          sha256_verify(specs[spec_idx].sha256,
                        tui_actions::sha256_tracked(result->resolved_destination,
                                                    section,
                                                    key,
                                                    "verifying"));
          tui::debug("fetch: %s sha256 verified",
                     result->resolved_destination.filename().string().c_str());
        } catch (std::exception const &e) {
          errors.push_back(get_source(specs[spec_idx].request) + ": " + e.what());
          tree_remove_best_effort(get_destination(specs[spec_idx].request));
        }
      }
    }
  }

  if (!errors.empty()) {
    // Update TUI to show failure before throwing
    std::string status_text{ "fetch failed: " + errors.front() };
    if (errors.size() > 1) {
      status_text += " (+" + std::to_string(errors.size() - 1) + " more)";
    }
    tui::section_set_content(
        section,
        tui::section_frame{ .label = "[" + key + "]",
                            .content = tui::static_text_data{ .text = status_text } });

    std::ostringstream oss;
    oss << "Fetch failed for " << key << ":\n";
    for (auto const &err : errors) { oss << "  " << err << "\n"; }
    throw_runtime_error({ oss.str() });
  }
}

// fetch = "source" or fetch = {source="..."} or fetch = {{...}}
void fetch_declared(sol::object const &fetch_obj,
                    cache::scoped_entry_lock const *lock,
                    pkg *p) {
  std::string const &identity{ p->cfg->identity };
  auto const specs{ parse_fetch_field(
      fetch_obj,
      lock->fetch_dir(),
      lock->stage_dir(),
      p->spec_file_path ? std::optional{ p->spec_file_path->parent_path() } : std::nullopt,
      identity) };
  execute_downloads(specs,
                    determine_downloads_needed(specs, lock->prior_fetch_dir(), identity),
                    identity,
                    p->tui_section);
}

void run_declarative_fetch(sol::object const &fetch_obj,
                           cache::scoped_entry_lock *lock,
                           engine &eng,
                           pkg *p) {
  // A submodules predicate is Lua run on fetch's workers: it gets FETCH's envy.* context.
  phase_context_guard const ctx_guard{ &eng,
                                       p,
                                       fetch_obj.lua_state(),
                                       lock->tmp_dir(),
                                       lock };

  // Ensure stage_dir exists (needed for git repos that clone directly there)
  std::error_code ec;
  std::filesystem::create_directories(lock->stage_dir(), ec);
  if (ec) { throw_runtime_error({ "Failed to create stage directory: ", ec.message() }); }

  fetch_declared(fetch_obj, lock, p);
}

}  // namespace

void run_fetch_phase(pkg *p, engine &eng) {
  phase_trace_scope const phase_scope{ p->cfg->identity,
                                       pkg_phase::pkg_fetch,
                                       std::chrono::steady_clock::now() };

  cache::scoped_entry_lock *lock = p->lock.get();
  if (!lock) { return; }  // cache hit — nothing to fetch

  if (lock->use_fetch_import()) {  // FETCH ran elsewhere
    lock->mark_fetched();
    return;
  }

  std::string const &identity{ p->cfg->identity };
  tui_actions::await_release_tracked(lock->fetch_dir(), p->tui_section, identity);
  set_aside_prior_fetch(lock);

  auto const lua_acc{ p->lua.lock() };
  sol::state_view lua_view{ *lua_acc };
  sol::object fetch_obj{ lua_view["FETCH"] };

  if (!fetch_obj.valid()) {
    // no FETCH field
  } else if (fetch_obj.is<sol::protected_function>()) {
    run_programmatic_fetch(fetch_obj.as<sol::protected_function>(),
                           lock,
                           identity,
                           eng,
                           p);
  } else if (fetch_obj.is<std::string>() || fetch_obj.is<sol::table>()) {
    run_declarative_fetch(fetch_obj, lock, eng, p);
  } else {
    throw_runtime_error(
        { "Fetch field must be nil, string, table, or function in ", identity });
  }
  lock->mark_fetched();
}

}  // namespace envy
