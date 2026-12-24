#include "shell_hooks.h"

#include "embedded_init_resources.h"
#include "sha256.h"
#include "tui.h"
#include "util.h"
#include "version.h"

#include <exception>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace envy::shell_hooks {

namespace {

struct hook_resource {
  char const *ext;
  packed_resource res;
};

constexpr hook_resource kHooks[] = {
  { "bash", embedded::kShellHookBash },
  { "zsh", embedded::kShellHookZsh },
  { "fish", embedded::kShellHookFish },
  { "ps1", embedded::kShellHookPs1 },
};

struct hook_stamp {
  std::string_view writer;  // the envy version that wrote the file
  std::string_view digest;  // the hook resource that file came from
};

// Line 2 of every hook, in each shell's assignment syntax: <version>:<digest>. A file from
// the retired integer scheme, an unstamped one and a missing one all read as {}.
hook_stamp stamp_of(std::string_view content) {
  constexpr std::string_view kKey{ "_ENVY_HOOK_STAMP" };
  auto const key{ content.find(kKey) };
  if (key == std::string_view::npos) { return {}; }
  auto const begin{ content.find_first_not_of("= \"", key + kKey.size()) };
  if (begin == std::string_view::npos) { return {}; }
  auto const end{ content.find_first_of("\"\r\n \t", begin) };
  auto const token{ content.substr(begin, end - begin) };  // npos-safe: substr clamps
  auto const colon{ token.find(':') };
  return colon == std::string_view::npos
             ? hook_stamp{}
             : hook_stamp{ token.substr(0, colon), token.substr(colon + 1) };
}

// True if `path` already holds `res`, by size and sha256: every deploy checks, and this
// skips decoding the xz pack up to the hook. Unreadable counts as not held: rewrite it.
bool holds(std::filesystem::path const &path, packed_resource const &res) {
  std::error_code ec;
  auto const size{ std::filesystem::file_size(path, ec) };
  try {
    return !ec && size == res.size && sha256(path) == res.sha256;
  } catch (std::exception const &) { return false; }
}

std::string read_text(std::filesystem::path const &path) {
  std::ifstream in{ path, std::ios::binary };
  return { std::istreambuf_iterator<char>{ in }, std::istreambuf_iterator<char>{} };
}

}  // namespace

std::string updated_message(std::vector<char const *> const &shells) {
  if (shells.empty()) { return {}; }

  std::string names;
  for (auto const *ext : shells) {
    if (!names.empty()) { names += ", "; }
    names += ext;
  }
  return "Shell hook" + std::string{ shells.size() > 1 ? "s" : "" } + " updated (" +
         names + ") — restart your shell";
}

int ensure(std::filesystem::path const &cache_root) {
  namespace fs = std::filesystem;
  fs::path const shell_dir{ cache_root / "shell" };
  int written{ 0 };
  std::vector<char const *> refreshed;  // shells whose hook changed, not first written

  std::error_code ec;
  fs::create_directories(shell_dir, ec);
  if (ec) {
    tui::warn("Failed to create shell hook directory %s: %s",
              shell_dir.string().c_str(),
              ec.message().c_str());
    return 0;
  }

  for (auto const &h : kHooks) {
    fs::path const hook_path{ shell_dir / ("hook." + std::string{ h.ext }) };
    try {
      util_retry_refused([&] {  // looking again each try: the other envy wrote it too
        if (holds(hook_path, h.res)) { return; }
        std::string const want{ util_unpack_resource(h.res) };
        std::string const have{ read_text(hook_path) };

        // Binaries live in <root>/envy/<version>/, yet every one writes this one file: a
        // pinned project and a newer envy meet here, and must not trade writes forever.
        hook_stamp const mine{ stamp_of(want) }, theirs{ stamp_of(have) };
        if (theirs.writer != mine.writer) {  // our own version's copy we always repair
          if (theirs.digest == mine.digest) { return; }  // same hook, another one's label
          if (version_is_newer(theirs.writer, mine.writer)) { return; }  // a newer envy's
        }

        bool const was_update{ fs::exists(hook_path) };
        util_write_file(hook_path, want);
        ++written;
        if (was_update) { refreshed.push_back(h.ext); }
      });
    } catch (std::exception const &e) {
      tui::warn("Failed to write shell hook (%s): %s", h.ext, e.what());
    }
  }

  if (std::string const said{ updated_message(refreshed) }; !said.empty()) {
    tui::info("%s", said.c_str());
  }

  return written;
}

}  // namespace envy::shell_hooks
