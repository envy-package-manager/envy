#include "cmd_fetch.h"

#include "fetch.h"
#include "glob.h"
#include "phases/phase_fetch.h"
#include "platform.h"
#include "tui.h"
#include "tui_actions.h"
#include "uri.h"
#include "util.h"

#include "cli_parse.h"

#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>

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

cmd_fetch::cmd_fetch(cmd_fetch::cfg cfg,
                     std::optional<std::filesystem::path> const & /*cli_cache_root*/)
    : cfg_{ std::move(cfg) } {}

void cmd_fetch::execute() {
  if (cfg_.source.empty()) { throw_runtime_error({ "fetch: source URI is empty" }); }
  if (cfg_.destination.empty()) {
    throw_runtime_error({ "fetch: destination path is empty" });
  }

  auto const scheme{ uri_classify(cfg_.source).scheme };
  bool const git{ scheme == uri_scheme::GIT || scheme == uri_scheme::GIT_HTTPS };
  if (git && (!cfg_.ref.has_value() || cfg_.ref->empty())) {
    throw_runtime_error({ "fetch: git sources require --ref <sha|branch|tag>" });
  }

  // A file is replaced only by a whole download, never by a failed one. A directory is
  // filled in place, and a pipe or a device written to.
  std::error_code ec;
  auto const existing{ std::filesystem::status(cfg_.destination, ec) };
  bool const replaces{ std::filesystem::is_regular_file(existing) };
  auto const dest{ replaces ? std::filesystem::canonical(cfg_.destination)
                            : cfg_.destination };
  scoped_path_cleanup temp{ replaces && !git ? util_temp_sibling(dest)
                                             : std::filesystem::path{} };

  bool const local{ scheme == uri_scheme::LOCAL_FILE_ABSOLUTE ||
                    scheme == uri_scheme::LOCAL_FILE_RELATIVE };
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

  if (std::holds_alternative<std::string>(results[0])) {
    throw_runtime_error({ "fetch: ", std::get<std::string>(results[0]) });
  }

  if (!temp.path().empty()) {
    if (!local) { std::filesystem::permissions(temp.path(), existing.permissions(), ec); }
    fetch_await_release(temp.path(), [](fetch_release_progress const &) {}, {});
    platform::atomic_rename(temp.path(), dest);
    temp.release();
  }
  tui::debug("Fetched %s -> %s", cfg_.source.c_str(), dest.string().c_str());
}

}  // namespace envy
