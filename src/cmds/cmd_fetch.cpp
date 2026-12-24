#include "cmd_fetch.h"

#include "fetch.h"
#include "glob.h"
#include "phases/phase_fetch.h"
#include "platform.h"
#include "tree_hash.h"
#include "tui.h"
#include "tui_actions.h"
#include "uri.h"
#include "util.h"

#include "cli_parse.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace envy {

cli_cmd &cmd_fetch::register_cli(cli_cmd &app, cfg &c) {
  auto &sub{ app.sub("fetch", "Download resource to local file") };
  sub.pos("source", c.source, "Source URI (http/https/git/etc.)").required();
  sub.pos("destination", c.destination, "Destination file path").required();
  sub.opt("--manifest-root",
          c.manifest_root,
          "Manifest root for resolving relative file URIs");
  sub.opt("--ref", c.ref, "Git ref (full commit SHA, branch, or tag) for git sources");
  sub.flag("--submodules", c.submodules, "Recurse into every git submodule");
  sub.opt(
      "--submodule-filter",
      c.submodule_filter,
      "Recurse into submodules matching this path selector ('!' excludes); repeatable");
  return sub;
}

namespace {

// Holds a git destination, new or empty but for `clone*`, against other envy fetches.
platform::file_lock claim_clone_dest(std::filesystem::path const &dest,
                                     std::string const &clone) {
  auto const require_vacant{ [&] {
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::symlink_status(dest, ec))) { return; }
    bool vacant{ std::filesystem::is_directory(dest, ec) };
    if (vacant) {
      for (auto const &entry : std::filesystem::directory_iterator{ dest }) {
        vacant &= util_path_to_utf8(entry.path().filename()).starts_with(clone);
      }
    }
    if (!vacant) {
      throw_runtime_error(
          { "fetch: git destination exists and is not an empty directory: ", dest });
    }
  } };

  require_vacant();  // first, so that a refusal changes nothing
  std::filesystem::create_directories(dest);
  auto lock{ platform::file_lock::try_acquire(dest / (clone + ".lock")) };
  if (!lock) {
    throw_runtime_error({ "fetch: another envy fetch is cloning into ", dest });
  }
  require_vacant();  // it may have finished meanwhile
  return lock;
}

}  // namespace

cmd_fetch::cmd_fetch(cmd_fetch::cfg cfg,
                     std::optional<std::filesystem::path> const & /*cli_cache_root*/)
    : cfg_{ std::move(cfg) } {}

void cmd_fetch::execute() {
  if (cfg_.source.empty()) { throw_runtime_error({ "fetch: source URI is empty" }); }
  if (cfg_.destination.empty()) {
    throw_runtime_error({ "fetch: destination path is empty" });
  }

  auto const source{ uri_classify(cfg_.source) };
  bool const git{ source.scheme == uri_scheme::GIT ||
                  source.scheme == uri_scheme::GIT_HTTPS };
  bool const local{ source.scheme == uri_scheme::LOCAL_FILE_ABSOLUTE ||
                    source.scheme == uri_scheme::LOCAL_FILE_RELATIVE };
  if (git && (!cfg_.ref.has_value() || cfg_.ref->empty())) {
    throw_runtime_error({ "fetch: git sources require --ref <sha|branch|tag>" });
  }

  // A file appears, or is replaced, only once whole. A directory is copied in place, and a
  // pipe or a device written to.
  namespace fs = std::filesystem;
  std::error_code ec;
  auto const existing{ fs::status(cfg_.destination, ec) };
  bool const replaces{ fs::is_regular_file(existing) };
  auto const dest{ replaces ? fs::canonical(cfg_.destination) : cfg_.destination };
  bool const absent{ !fs::exists(fs::symlink_status(dest, ec)) };
  bool const tree{ local && fs::is_directory(cfg_.manifest_root.value_or(fs::path{}) /
                                             source.canonical) };
  // A clone is made inside its destination, which may be a mount point or a shell's cwd,
  // and moved up whole. The name is fixed so the next run clears what a killed one left.
  std::string const clone{ std::string{ kUtilTempPrefix } + "clone" };
  struct made_dir {
    fs::path path;
    ~made_dir() {  // gone again if a failure leaves it empty
      std::error_code ignored;
      fs::remove(path, ignored);
    }
  } const made{ git && absent ? dest : fs::path{} };
  std::optional<platform::file_lock> claim;
  if (git) { claim.emplace(claim_clone_dest(dest, clone)); }
  scoped_path_cleanup temp{ git ? dest / clone
                            : replaces || (absent && !tree && dest.has_filename())
                                ? util_temp_sibling(dest)
                                : fs::path{} };
  if (git && (ec = tree_remove_insisting(temp.path()))) {
    throw_runtime_error({ "fetch: cannot clear ", temp.path(), ": ", ec.message() });
  }

  auto req{ url_to_fetch_request(
      { .source = cfg_.source,
        .ref = cfg_.ref,
        .submodules = cfg_.submodules || !cfg_.submodule_filter.empty()
                          ? std::optional{ glob_parse_filter(cfg_.submodule_filter,
                                                             "fetch",
                                                             "--submodule-filter") }
                          : std::nullopt },
      temp.path().empty() ? dest : temp.path(),
      "fetch",
      cfg_.manifest_root) };

  // The whole job of this command is a download, so it draws a bar like any other.
  auto const results{
    tui_actions::fetch_tracked({ std::move(req) }, "fetch", { cfg_.source })
  };
  if (results.empty()) { throw_runtime_error({ "fetch: no result returned" }); }

  if (auto const *failed{ std::get_if<std::string>(&results[0]) }) {
    std::string text{ *failed };
    auto const name{ temp.path().string() };  // envy's own: the user named `dest`
    if (auto const at{ text.find(name) }; !name.empty() && at != std::string::npos) {
      text.replace(at, name.size(), dest.string());
    }
    throw_runtime_error({ "fetch: ", text });
  }

  if (git) {
    std::vector<fs::directory_entry> const cloned{ fs::directory_iterator{ temp.path() },
                                                   fs::directory_iterator{} };
    for (auto const &entry : cloned) {
      platform::atomic_rename(entry.path(), dest / entry.path().filename());
    }
  } else if (!temp.path().empty()) {
    if (replaces && !local) { fs::permissions(temp.path(), existing.permissions(), ec); }
    fetch_await_release(temp.path(), [](fetch_release_progress const &) {}, {});
    platform::atomic_rename(temp.path(), dest);
    temp.release();
  }
  tui::debug("Fetched %s -> %s", cfg_.source.c_str(), dest.string().c_str());
}

}  // namespace envy
