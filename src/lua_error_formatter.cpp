#include "lua_error_formatter.h"

#include "pkg_cfg.h"

#include "sol/sol.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string_view>

namespace envy {

// The innermost line of the spec itself in a Lua error, whichever file raised it; nullopt
// when no frame is the spec's (exposed for unit testing).
std::optional<int> extract_line_number(std::string_view error_msg,
                                       std::filesystem::path const &spec_path) {
  // The spec as Lua prints it (luaO_chunkid): past the limit, "..." and the path's end.
  std::string const where{ [&] {
    std::string const path{ spec_path.string() };
    if (path.size() < LUA_IDSIZE) { return path + ":"; }
    return "..." + path.substr(path.size() - (LUA_IDSIZE - 4)) + ":";
  }() };

  for (size_t at{ error_msg.find(where) }; at != std::string_view::npos;
       at = error_msg.find(where, at + 1)) {
    if (at && !std::isspace(static_cast<unsigned char>(error_msg[at - 1]))) { continue; }
    std::string_view const rest{ error_msg.substr(at + where.size()) };
    int line{};
    auto const [end, ec]{ std::from_chars(rest.data(), rest.data() + rest.size(), line) };
    if (ec == std::errc{} && end != rest.data() + rest.size() && *end == ':') {
      return line;
    }
  }
  return std::nullopt;
}

// Build provenance chain by walking parent pointers (for unit testing)
std::vector<pkg_cfg const *> build_provenance_chain(pkg_cfg const *spec) {
  std::vector<pkg_cfg const *> chain;
  while (spec) {
    chain.push_back(spec);
    spec = spec->parent;
  }
  return chain;
}

namespace {

// Who asked for `cfg`, one line per level; empty for a manifest's own package.
std::string provenance_text(pkg_cfg const &cfg) {
  auto const chain{ build_provenance_chain(&cfg) };
  if (chain.size() < 2) { return {}; }
  std::string out{ "Provenance chain:\n" };
  for (size_t i{ 0 }; i < chain.size(); ++i) {
    out.append(2 * (i + 1), ' ').append("<- ").append(chain[i]->identity);
    if (auto const &file{ chain[i]->declaring_file_path }; !file.empty()) {
      out += " (declared in " + file.filename().string() + ")";
    }
    out += '\n';
  }
  return out;
}

// Whether `text` says `identity`; as a path component (its cache entry) doesn't count.
bool names_package(std::string_view text, std::string_view identity) {
  for (size_t at{ text.find(identity) }; at != std::string_view::npos;
       at = text.find(identity, at + 1)) {
    if (at == 0 || (text[at - 1] != '/' && text[at - 1] != '\\')) { return true; }
  }
  return false;
}

}  // namespace

std::string format_pkg_error(pkg_cfg const &cfg,
                             std::string_view phase,
                             std::string const &error) {
  std::string out{ names_package(error, cfg.identity)
                       ? error
                       : cfg.identity + ": " + std::string{ phase } + ": " + error };
  if (auto const chain{ provenance_text(cfg) }; out.find(chain) == std::string::npos) {
    out += "\n" + chain;
  }
  return out;
}

struct parsed_lua_error {
  std::string message;                    // Every line ahead of the traceback
  std::vector<std::string> stack_frames;  // Cleaned stack frames
};

parsed_lua_error parse_lua_error(std::string const &msg) {
  parsed_lua_error parsed;
  std::istringstream iss{ msg };
  std::string line;
  bool in_stack{ false };
  bool stack_seen{ false };

  while (std::getline(iss, line)) {
    if (!in_stack) {
      if (line.rfind("stack traceback:", 0) == 0) {
        in_stack = true;
        stack_seen = true;
        continue;
      }
      if (!parsed.message.empty() || !line.empty()) { parsed.message += line + '\n'; }
      continue;
    }

    // Skip duplicate stack traceback headers
    if (line.rfind("stack traceback:", 0) == 0) {
      if (stack_seen) { break; }
      stack_seen = true;
      continue;
    }

    // Trim leading whitespace
    auto start{ line.find_first_not_of(" \t") };
    if (start == std::string::npos) { continue; }
    line = line.substr(start);

    // Drop noisy frames that don't help users: C functions and envy's own Lua, whose chunk
    // names CMakeLists.txt gives envy_luac.
    constexpr std::string_view kEnvyChunks[]{ "envy.prelude:", "envy.extend:" };
    if (line.rfind("[C]:", 0) == 0) { continue; }
    if (std::ranges::any_of(kEnvyChunks,
                            [&](std::string_view c) { return line.starts_with(c); })) {
      continue;
    }

    parsed.stack_frames.push_back(line);
  }

  parsed.message.resize(parsed.message.find_last_not_of('\n') + 1);
  return parsed;
}

std::string format_lua_error(lua_error_context const &ctx) {
  std::ostringstream oss;

  parsed_lua_error parsed{ parse_lua_error(ctx.lua_error_message) };

  // Header: identity with options
  oss << "Lua error in " << ctx.r->cfg->identity;
  if (!ctx.r->cfg->serialized_options.empty() && ctx.r->cfg->serialized_options != "{}") {
    oss << ctx.r->cfg->serialized_options;
  }
  oss << ":\n  " << (parsed.message.empty() ? ctx.lua_error_message : parsed.message)
      << "\n";

  if (!parsed.stack_frames.empty()) {
    oss << "Stack traceback:\n";
    for (auto const &frame : parsed.stack_frames) { oss << "  " << frame << "\n"; }
  }

  oss << "\n";

  // Spec file path with line number
  if (ctx.r->spec_file_path) {
    oss << "Spec file: " << ctx.r->spec_file_path->string();
    if (auto const line{
            extract_line_number(ctx.lua_error_message, *ctx.r->spec_file_path) }) {
      oss << ":" << *line;
    }
    oss << "\n";
  }

  // Declared in (provenance)
  if (!ctx.r->cfg->declaring_file_path.empty()) {
    oss << "Declared in: " << ctx.r->cfg->declaring_file_path.string() << "\n";
  }

  // Phase
  if (!ctx.phase.empty()) { oss << "Phase: " << ctx.phase << "\n"; }

  // Options
  if (!ctx.r->cfg->serialized_options.empty()) {
    oss << "Options: " << ctx.r->cfg->serialized_options << "\n";
  }

  // Provenance chain (if nested dependencies)
  if (auto const chain{ provenance_text(*ctx.r->cfg) }; !chain.empty()) {
    oss << "\n" << chain;
  }

  return oss.str();
}

}  // namespace envy
