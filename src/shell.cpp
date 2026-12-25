#include "shell.h"
#include "blake3_util.h"
#include "platform.h"
#include "sol_util.h"
#include "util.h"

#include "sol/sol.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace envy {

std::optional<std::filesystem::path> shell_find_executable(
    std::string_view name,
    std::string_view path_list,
    std::filesystem::path const &base,
    function_ref<bool(std::filesystem::path const &)> skip) {
#ifdef _WIN32
  constexpr char kSep{ ';' };
  std::vector<std::string> const names{ [&] {
    auto const lower{ [](std::string_view s) {
      std::string out{ s };
      for (char &c : out) { c = (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; }
      return out;
    } };
    char const *env{ std::getenv("PATHEXT") };
    std::string const have{ lower(std::filesystem::path{ name }.extension().string()) };
    std::vector<std::string> out;
    std::string_view rest{ env && *env ? env : ".COM;.EXE;.BAT;.CMD" };
    while (!rest.empty()) {
      size_t const semi{ rest.find(';') };
      std::string const ext{ lower(rest.substr(0, semi)) };
      rest = semi == std::string_view::npos ? std::string_view{} : rest.substr(semi + 1);
      if (ext.empty()) { continue; }
      if (ext == have) { out.insert(out.begin(), std::string{ name }); }  // `tool.bat`
      out.push_back(std::string{ name } + ext);
    }
    return out;
  }() };
#else
  constexpr char kSep{ ':' };
  std::vector<std::string> const names{ std::string{ name } };
#endif

#ifdef _WIN32
  // A Store alias (python.exe in WindowsApps) is an empty reparse point: present and not a
  // directory is all CreateProcess needs. Entries decode as UTF-8, as the env reads.
  auto const runnable{ [](std::filesystem::path const &p) {
    std::error_code ec;
    auto const st{ std::filesystem::symlink_status(p, ec) };
    return !ec && std::filesystem::exists(st) && !std::filesystem::is_directory(st);
  } };
  auto const dir_of{ [](std::string_view e) {
    return std::filesystem::path{
      std::u8string_view{ reinterpret_cast<char8_t const *>(e.data()), e.size() }
    };
  } };
#else
  auto const runnable{ [](std::filesystem::path const &p) {
    return platform::can_execute_file(p);
  } };
  auto const dir_of{ [](std::string_view e) { return std::filesystem::path{ e }; } };
#endif

  for (std::string_view rest{ path_list }; !rest.empty();) {
    size_t const sep{ rest.find(kSep) };
    std::string_view entry{ rest.substr(0, sep) };
    rest = sep == std::string_view::npos ? std::string_view{} : rest.substr(sep + 1);
#ifdef _WIN32
    if (entry.size() >= 2 && entry.front() == '"' && entry.back() == '"') {
      entry = entry.substr(1, entry.size() - 2);
    }
#endif
    if (entry.empty()) { continue; }  // the cwd: a hijack nobody opted into
    std::filesystem::path const dir{ base / dir_of(entry) };
    for (auto const &n : names) {
      if (auto candidate{ dir / n }; runnable(candidate) && !(skip && skip(candidate))) {
        return candidate;
      }
    }
  }
  return std::nullopt;
}

resolved_shell shell_resolve_default(default_shell_cfg_t const *cfg) {
  if (cfg && *cfg) {
    return envy::visit(
        match{ [](shell_choice choice) { return resolved_shell{ choice }; },
               [](custom_shell const &custom) {
                 return envy::visit(
                     [](auto const &custom_cfg) { return resolved_shell{ custom_cfg }; },
                     custom);
               } },
        **cfg);
  }
  return kShellPlatformDefault;
}

void shell_append_quoted_posix(std::string &out, std::string_view v) {
  out += '\'';
  for (char const c : v) {
    out += (c == '\'') ? std::string_view{ "'\\''" } : std::string_view{ &c, 1 };
  }
  out += '\'';
}

void shell_append_quoted_pwsh(std::string &out, std::string_view v) {
  out += '\'';
  for (size_t i{ 0 }; i < v.size(); ++i) {
    if (v[i] == '\'') {
      out += "''";
    } else if (i + 2 < v.size() && v.substr(i, 2) == "\xE2\x80" &&
               static_cast<unsigned char>(v[i + 2]) >= 0x98 &&
               static_cast<unsigned char>(v[i + 2]) <= 0x9B) {
      out.append(v.substr(i, 3)).append(v.substr(i, 3));
      i += 2;
    } else {
      out += v[i];
    }
  }
  out += '\'';
}

std::string shell_quote_argv(std::vector<std::string> const &argv, shell_choice shell) {
  bool const posix{ shell == shell_choice::bash || shell == shell_choice::sh };
  bool const pwsh{ shell == shell_choice::powershell };
  auto const plain{ [&](std::string_view arg) {
    return !arg.empty() && std::ranges::all_of(arg, [&](char c) {
      bool const common{ (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
                         c == ':' || c == '+' };
      return common || (posix ? c == '/' || c == '@' || c == ',' : c == '\\') ||
             (pwsh && c == '/');  // not cmd, which ends a bare command name at '/'
    });
  } };
  auto const refuse{ [&](std::string_view arg, std::string_view why) {  // never POSIX
    throw_runtime_error(
        { pwsh ? "PowerShell" : "cmd", " cannot quote '", arg, "': ", why });
  } };
  bool const batch{ !posix && !argv.empty() && [&] {
    std::string ext{ std::filesystem::path{ argv.front() }.extension().string() };
    for (char &c : ext) { c = (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; }
    return ext == ".bat" || ext == ".cmd";
  }() };

  std::string out{ pwsh ? "& " : batch ? "call " : "" };
  for (std::size_t i{ 0 }; i < argv.size(); ++i) {
    std::string_view const arg{ argv[i] };
    if (i) { out += ' '; }
    if (!posix && arg.find_first_of("\r\n") != std::string_view::npos) {
      refuse(arg, "a line break ends the script line");
    }
    // A bare program word may be a keyword (`if`, `time`) or a cmd builtin (`start`);
    // quoted, it can only name a program. PowerShell's `&` already says so.
    bool const bare_program{ i == 0 && arg.find_first_of(posix ? "/" : "/\\:") ==
                                           std::string_view::npos };
    if (posix) {
      if (plain(arg) && !bare_program) {
        out += arg;
      } else {
        shell_append_quoted_posix(out, arg);
      }
    } else if (pwsh) {
      if (arg.empty()) { refuse(arg, "powershell.exe drops an empty argument"); }
      if (arg.find('"') != std::string_view::npos) {
        refuse(arg, "powershell.exe passes '\"' to a program unescaped");
      }
      if (arg.back() == '\\' && arg.find_first_of(" \t") != std::string_view::npos) {
        refuse(arg, "powershell.exe turns a trailing '\\' into an escaped quote");
      }
      if (batch && arg.find_first_of("&|<>^%!") != std::string_view::npos) {
        refuse(arg,
               "powershell.exe hands a .bat/.cmd its arguments through cmd, unquoted");
      }
      if (plain(arg) && arg.front() != '-') {  // a bare `-a.b` arrives as `-a` and `.b`
        out += arg;
      } else {
        shell_append_quoted_pwsh(out, arg);
      }
    } else {
      if (arg.find('"') != std::string_view::npos) {
        refuse(arg, "'\"' survives no cmd quoting");
      }
      if (batch && arg.find_first_of("%^") != std::string_view::npos) {
        refuse(arg, "'call' expands '%' and doubles '^' again");
      }
      if (plain(arg) && !bare_program) {
        out += arg;
        continue;
      }
      out += '"';
      for (char const c : arg) { out += c == '%' ? "%%" : std::string_view{ &c, 1 }; }
      std::size_t const last{ arg.find_last_not_of('\\') };  // trailing `\` doubles, or
      out.append(last == std::string_view::npos ? arg.size() : arg.size() - last - 1,
                 '\\');  // the program's parser reads `\"` as an escaped quote
      out += '"';
    }
  }
  return out;
}

namespace {

std::string_view cmd_past(std::string_view s, std::string_view chars) {
  return s.substr(std::min(s.find_first_not_of(chars), s.size()));
}

// Whether `s` starts with the lowercase `word`, whole and in any case.
bool cmd_leads(std::string_view s, std::string_view word) {
  return s.size() >= word.size() &&
         std::ranges::equal(
             s.substr(0, word.size()),
             word,
             {},
             [](char c) {
               return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
             }) &&
         (s.size() == word.size() || !util_ascii_is_alnum(s[word.size()]));
}

// Whether `command` is an `exit`, or an `if`, `else` or `do` with one: not `cmd /c exit`.
bool cmd_exits(std::string_view command) {
  std::string_view before;  // the word before this one
  for (auto rest{ command }; !rest.empty();) {
    auto const word{ rest.substr(0, rest.find_first_of(" \t")) };
    if (cmd_leads(word, "exit") && (word.size() == 4 || word[4] == '/')) {
      return before.empty() || (before.front() != '/' &&
                                (cmd_leads(command, "if") || cmd_leads(command, "else") ||
                                 cmd_leads(command, "do")));
    }
    before = word;
    rest = cmd_past(rest.substr(word.size()), " \t");
  }
  return false;
}

}  // namespace

std::string shell_cmd_script(std::string_view script, bool check) {
  // A bare `exit /b` ends `cmd /c` with 0, and %errorlevel% on the failing line itself
  // would be the one before it: a line of its own reads the right one.
  std::string out{ "@echo off\r\n" };
  if (check) {
    out +=
        "goto :__envy_script\r\n:__envy_failed\r\n@exit /b %errorlevel%\r\n"
        ":__envy_script\r\n";
  }
  bool listing{ false };    // between a `for`'s `in (` and its `)`
  bool continued{ false };  // the line before ended in `^`
  for (std::size_t at{ 0 }; at < script.size();) {
    std::size_t const end{ std::min(script.find_first_of("\r\n", at), script.size()) };
    std::string_view const line{ script.substr(at, end - at) };
    at = end + (script.substr(end, 2) == "\r\n" ? 2 : 1);

    auto const text{ cmd_past(line, " \t@") };
    bool const inert{ !continued &&
                      (text.empty() || text.front() == ':' || cmd_leads(text, "rem")) };

    bool quoted{ false }, escaped{ false }, opens{ false }, chained{ false };
    bool exits{ false };      // the line's last command is an exit
    std::size_t begins{ 0 };  // the command being read
    auto const command_ends{ [&](std::size_t i) {
      auto const command{ cmd_past(line.substr(begins, i - begins), " \t@") };
      begins = i + 1;
      auto const redirect{ command.find_first_of("<>") };  // `(x) > out`, `(x) 2>nul`
      if (command.empty() || redirect == 0 ||
          (redirect == 1 && command[0] >= '0' && command[0] <= '9')) {
        return;
      }
      exits = cmd_exits(command);
    } };
    for (std::size_t i{ 0 }; i < line.size() && !inert; ++i) {
      char const c{ line[i] };
      if (std::exchange(escaped, !escaped && !quoted && c == '^')) {
        opens = false;
        continue;
      }
      if (c == '"') { quoted = !quoted; }
      if (c != ' ' && c != '\t') { opens = !quoted && c == '('; }
      if (quoted) { continue; }
      bool const chains{ c == '|' || (c == '&' && (i == 0 || line[i - 1] != '>')) };
      chained = chained || chains;
      if (chains || c == '(' || c == ')') { command_ends(i); }
      if (c == ')') { listing = false; }
      if (c != '(') { continue; }
      auto const head{ line.substr(0, i) };  // does a word `in` come before the `(`?
      auto const last{ head.find_last_not_of(" \t") };
      listing = listing || (last != std::string_view::npos && last >= 2 &&
                            cmd_leads(head.substr(last - 1), "in") &&
                            !util_ascii_is_alnum(head[last - 2]));
    }
    if (!inert) { command_ends(line.size()); }

    auto const after{ cmd_past(text, ") \t") };  // `) else x` and `) do x` check their x
    bool const closing{ text.starts_with(')') && !chained && !cmd_leads(after, "else") &&
                        !cmd_leads(after, "do") };
    out += line;
    if (check && !(inert || closing || listing || opens || quoted || escaped || exits)) {
      // No space first: `set X=v` would keep it. After an exit, a goto ends with 0.
      out += "|| goto :__envy_failed";
    }
    out += "\r\n";
    continued = escaped;
  }
  return out;
}

shell_choice shell_parse_choice(std::optional<std::string_view> value) {
#if defined(_WIN32)
  if (!value || value->empty()) { return shell_choice::powershell; }
  if (*value == "powershell") { return shell_choice::powershell; }
  if (*value == "cmd") { return shell_choice::cmd; }
  throw std::invalid_argument("shell option must be 'powershell' or 'cmd' on Windows");
#else
  if (!value || value->empty()) { return shell_choice::bash; }
  if (*value == "bash") { return shell_choice::bash; }
  if (*value == "sh") { return shell_choice::sh; }
  throw std::invalid_argument("shell option must be 'bash' or 'sh' on POSIX");
#endif
}

namespace {

template <typename T>
void validate_shell_config(T const &shell_cfg) {
  if (shell_cfg.argv.empty()) {
    throw_runtime_error({ "Custom shell argv must be non-empty" });
  }

  auto const shell_path{ std::filesystem::path{ shell_cfg.argv[0] } };

  // Check if shell executable exists
  std::error_code ec;
  if (!std::filesystem::exists(shell_path, ec)) {
    throw_runtime_error({ "Custom shell executable not found: ", shell_path });
  }

  // Check if it's a regular file (not a directory)
  if (!std::filesystem::is_regular_file(shell_path, ec)) {
    throw_runtime_error({ "Custom shell path is not a regular file: ", shell_path });
  }

  // Note: We don't check executable permission on Windows (no reliable portable way)
  // On POSIX, we could use std::filesystem::perms, but that's also unreliable
  // (doesn't account for ACLs, setuid, etc.). Better to fail at execution time.
}

}  // namespace

std::filesystem::path shell_script_file(std::string_view content,
                                        std::string_view ext,
                                        std::filesystem::path const &dir) {
  std::string keyed{ ext };
  keyed.push_back('\0');
  keyed.append(content);
  auto const digest{ blake3_hash(keyed.data(), keyed.size()) };
  std::filesystem::path const file{ dir / (util_bytes_to_hex(digest.data(), 8) +
                                           std::string{ ext }) };
  auto const whole{ [&] {  // read, not trusted by name: a power loss can empty it
    std::error_code ec;
    return std::filesystem::exists(file, ec) && util_read_file_or_empty(file) == content;
  } };
  if (whole()) { return file; }
  std::filesystem::create_directories(dir);
  try {
    util_write_file(file, content);
  } catch (std::exception const &) {
    // A concurrent run renamed the same bytes in first, and Windows refuses to replace
    // the copy its shell has open.
    if (!whole()) { throw; }
  }
  return file;
}

void shell_check_command_shell(resolved_shell const &shell) {
  auto const is_cmd{ [](std::vector<std::string> const &argv) {
    if (argv.empty()) { return false; }
    auto const file{ util_path_from_utf8(argv.front()).filename().string() };
    return util_iequals_ascii(file, "cmd") || util_iequals_ascii(file, "cmd.exe");
  } };
  auto const *const builtin{ std::get_if<shell_choice>(&shell) };
  if (envy::visit(match{ [](shell_choice c) { return c == shell_choice::cmd; },
                         [&](custom_shell_inline const &s) { return is_cmd(s.argv); },
                         [&](custom_shell_file const &s) { return is_cmd(s.argv); } },
                  shell)) {
    throw_runtime_error(
        { "a COMMANDS string cannot run in cmd, which re-parses its arguments as code; "
          "set DEFAULT_SHELL to ENVY_SHELL.POWERSHELL, or to a file shell that binds "
          "them, e.g. { file = { \"pwsh\", \"-NoProfile\", \"-File\" }, ext = \".ps1\" "
          "}" });
  }
#ifdef _WIN32
  if (builtin && *builtin != shell_choice::powershell) {
    throw_runtime_error({ "a COMMANDS string's shell, ",
                          *builtin == shell_choice::bash ? "bash" : "sh",
                          ", runs only on POSIX" });
  }
#else
  if (builtin && *builtin == shell_choice::powershell) {
    throw_runtime_error({ "a COMMANDS string's shell, powershell, runs only on Windows" });
  }
#endif
}

shell_command shell_command_for(resolved_shell const &shell,
                                std::string_view script,
                                std::string_view name,
                                std::vector<std::string> const &args,
                                std::filesystem::path const &script_dir,
                                shell_env_t const &run_env) {
  auto const with_args{ [&](std::vector<std::string> argv) {
    argv.insert(argv.end(), args.begin(), args.end());
    return shell_command{ .argv = std::move(argv), .env = {} };
  } };
  shell_check_command_shell(shell);
  return envy::visit(
      match{
          [&](shell_choice choice) {
            return shell_builtin_command(choice, script, name, args, script_dir, run_env);
          },
          [&](custom_shell_inline const &s) {
            auto argv{ s.argv };
            argv.emplace_back(script);
            return with_args(std::move(argv));
          },
          [&](custom_shell_file const &s) {
            auto argv{ s.argv };
            argv.push_back(
                util_path_to_utf8(shell_script_file(script, s.ext, script_dir)));
            return with_args(std::move(argv));
          } },
      shell);
}

void shell_validate_custom(custom_shell const &cfg) {
  envy::visit([](auto const &shell_cfg) { validate_shell_config(shell_cfg); }, cfg);
}

namespace {

// A custom shell's `file` or `inline` list: the interpreter, then its arguments.
std::vector<std::string> custom_argv(sol::table const &list, std::string const &mode) {
  std::vector<std::string> argv;
  for (auto const &elem : sol_util_list(list, "'" + mode + "'")) {
    if (!elem.is<std::string>()) {
      throw_runtime_error({ mode, " mode argv must contain only strings" });
    }
    argv.push_back(elem.as<std::string>());
  }
  if (argv.empty()) {
    throw_runtime_error(
        { mode, " mode argv must be non-empty (at least shell executable path)" });
  }
  return argv;
}

}  // namespace

custom_shell shell_parse_custom_from_lua(sol::table const &tbl) {
  // Check for 'file' and 'inline' keys
  sol::object file_obj{ tbl["file"] };
  sol::object inline_obj{ tbl["inline"] };

  bool const has_file{ file_obj.valid() && file_obj.get_type() != sol::type::lua_nil };
  bool const has_inline{ inline_obj.valid() &&
                         inline_obj.get_type() != sol::type::lua_nil };

  if (has_file && has_inline) {
    throw_runtime_error(
        { "custom shell table cannot have both 'file' and 'inline' keys" });
  }
  if (!has_file && !has_inline) {
    throw_runtime_error({ "custom shell table must have either 'file' or 'inline' key" });
  }

  if (has_file) {
    // Parse file mode - handle string shorthand: file = "/path" → file = {"/path"}
    std::vector<std::string> argv;

    if (file_obj.is<std::string>()) {
      argv.push_back(file_obj.as<std::string>());
    } else if (file_obj.is<sol::table>()) {
      argv = custom_argv(file_obj, "file");
    } else {
      throw_runtime_error({ "'file' key must be a string (path) or array of strings" });
    }

    // Get 'ext' field (required for file mode)
    sol::object ext_obj{ tbl["ext"] };
    if (!ext_obj.is<std::string>()) {
      throw_runtime_error({ "file mode requires 'ext' field (e.g., \".sh\", \".tcl\")" });
    }
    std::string ext{ ext_obj.as<std::string>() };

    return custom_shell_file{ std::move(argv), std::move(ext) };
  } else {
    if (!inline_obj.is<sol::table>()) {
      throw_runtime_error({ "'inline' key must be an array of strings" });
    }
    return custom_shell_inline{ custom_argv(inline_obj, "inline") };
  }
}

std::string shell_pipe::errors() const {
  constexpr long kMost{ 4096 };
  std::fseek(stderr_.get(), 0, SEEK_END);
  long const size{ std::max(0L, std::ftell(stderr_.get())) };
  std::fseek(stderr_.get(), std::max(0L, size - kMost), SEEK_SET);
  std::string text(static_cast<size_t>(std::min(size, kMost)), '\0');
  text.resize(std::fread(text.data(), 1, text.size(), stderr_.get()));
  return text;
}

}  // namespace envy
