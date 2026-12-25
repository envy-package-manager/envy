#if !defined(_WIN32)
#error "shell_win.cpp should only be compiled on Windows builds"
#else

#include "shell.h"

#include "platform.h"
#include "tui.h"
#include "util.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <variant>
#include <vector>

#include <io.h>
#include <share.h>

namespace envy {
namespace {

constexpr DWORD kPipeBufferSize{ 4096 };
constexpr DWORD kPipePollIntervalMs{ 10 };  // idle latency before re-peeking a pipe

HANDLE g_job_object{ NULL };

class handle_closer {
 public:
  handle_closer() = default;
  explicit handle_closer(HANDLE handle) : handle_{ handle } {}
  ~handle_closer() {
    if (handle_) { ::CloseHandle(handle_); }
  }

  handle_closer(handle_closer const &) = delete;
  handle_closer &operator=(handle_closer const &) = delete;

  HANDLE get() const { return handle_; }
  HANDLE release() {
    HANDLE tmp{ handle_ };
    handle_ = nullptr;
    return tmp;
  }
  void reset(HANDLE handle = nullptr) {
    if (handle_ && handle_ != handle) { ::CloseHandle(handle_); }
    handle_ = handle;
  }

 private:
  HANDLE handle_{ nullptr };
};

// A PROC_THREAD_ATTRIBUTE_LIST with room for `count` attributes. The values it is
// updated with are stored by pointer and must outlive it.
class proc_attribute_list {
 public:
  explicit proc_attribute_list(DWORD count) {
    SIZE_T size{ 0 };
    ::InitializeProcThreadAttributeList(nullptr, count, 0, &size);  // size query, FALSE ok
    storage_ = std::make_unique<std::byte[]>(size);
    if (!::InitializeProcThreadAttributeList(get(), count, 0, &size)) {
      throw_system_error(::GetLastError(),
                         std::system_category(),
                         { "InitializeProcThreadAttributeList failed" });
    }
  }
  ~proc_attribute_list() { ::DeleteProcThreadAttributeList(get()); }

  proc_attribute_list(proc_attribute_list const &) = delete;
  proc_attribute_list &operator=(proc_attribute_list const &) = delete;

  LPPROC_THREAD_ATTRIBUTE_LIST get() const {
    return reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.get());
  }

 private:
  std::unique_ptr<std::byte[]> storage_;
};

std::wstring utf8_to_wstring(std::string_view input) {
  if (input.empty()) { return {}; }
  // Use MB_ERR_INVALID_CHARS to detect malformed UTF-8; fall back to permissive mode on
  // error
  int required{ ::MultiByteToWideChar(CP_UTF8,
                                      MB_ERR_INVALID_CHARS,
                                      input.data(),
                                      static_cast<int>(input.size()),
                                      nullptr,
                                      0) };
  if (required == 0) {
    DWORD const err{ ::GetLastError() };
    if (err == ERROR_NO_UNICODE_TRANSLATION) {
      // Invalid UTF-8 sequence; retry without strict validation (replaces with U+FFFD)
      required = ::MultiByteToWideChar(CP_UTF8,
                                       0,
                                       input.data(),
                                       static_cast<int>(input.size()),
                                       nullptr,
                                       0);
      if (required == 0) {
        DWORD const err2{ ::GetLastError() };
        // Distinguish Unicode errors from other failures (buffer size, etc.)
        if (err2 == ERROR_NO_UNICODE_TRANSLATION) {
          throw_system_error(
              err2,
              std::system_category(),
              { "MultiByteToWideChar (permissive): invalid Unicode translation" });
        } else {
          throw_system_error(err2,
                             std::system_category(),
                             { "MultiByteToWideChar (permissive)" });
        }
      }
    } else {
      throw_system_error(err, std::system_category(), { "MultiByteToWideChar" });
    }
  }
  std::wstring result;
  result.resize(static_cast<size_t>(required));
  int const converted{ ::MultiByteToWideChar(CP_UTF8,
                                             0,
                                             input.data(),
                                             static_cast<int>(input.size()),
                                             result.data(),
                                             required) };
  if (converted == 0) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "MultiByteToWideChar" });
  }
  return result;
}

std::string wstring_to_utf8(std::wstring_view input) {
  if (input.empty()) { return {}; }
  // WC_ERR_INVALID_CHARS fails on unpaired surrogates; use permissive mode (flag 0)
  // which replaces unmappable chars with U+FFFD or default char
  int const required{ ::WideCharToMultiByte(CP_UTF8,
                                            0,
                                            input.data(),
                                            static_cast<int>(input.size()),
                                            nullptr,
                                            0,
                                            nullptr,
                                            nullptr) };
  if (required == 0) {
    // Conversion error; pipe output may contain invalid wide chars (rare)
    // Return empty string rather than crash - caller will get truncated output
    DWORD const err{ ::GetLastError() };
    if (err == ERROR_NO_UNICODE_TRANSLATION) { return {}; }
    throw_system_error(err, std::system_category(), { "WideCharToMultiByte" });
  }
  std::string result;
  result.resize(static_cast<size_t>(required));
  int const converted{ ::WideCharToMultiByte(CP_UTF8,
                                             0,
                                             input.data(),
                                             static_cast<int>(input.size()),
                                             result.data(),
                                             required,
                                             nullptr,
                                             nullptr) };
  if (converted == 0) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "WideCharToMultiByte" });
  }
  return result;
}

std::string base64(std::string_view bytes) {
  constexpr char kDigits[]{
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
  };
  auto const byte{ [&](size_t i) -> std::uint32_t {
    return i < bytes.size() ? static_cast<unsigned char>(bytes[i]) : 0u;
  } };
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  for (size_t i{ 0 }; i < bytes.size(); i += 3) {
    std::uint32_t const n{ byte(i) << 16 | byte(i + 1) << 8 | byte(i + 2) };
    out.push_back(kDigits[n >> 18 & 63]);
    out.push_back(kDigits[n >> 12 & 63]);
    out.push_back(i + 1 < bytes.size() ? kDigits[n >> 6 & 63] : '=');
    out.push_back(i + 2 < bytes.size() ? kDigits[n & 63] : '=');
  }
  return out;
}

// The one PowerShell wrapper, for phases and COMMANDS. The script rides in base64 and
// runs whole as a scriptblock, so here-strings, `else` lines and backtick continuations
// stay intact. `check` stops at a cmdlet error ('Stop') and, through PowerShell's own
// parser, after any statement leaving $LASTEXITCODE nonzero, except inside a class body (a
// method runs to its end; the statement calling it stops) or a data section (whose
// restricted language has no `exit`). `command` splats args from ENVY_COMMAND_ARGS0..n
// (joined: "a" then ":<base64>" per arg, so never empty) and drops them first.
std::string build_powershell_script_contents(std::string_view script,
                                             bool check,
                                             bool command) {
  std::string out{ check ? "using namespace System.Management.Automation.Language\r\n"
                           "$ErrorActionPreference='Stop'\r\n"
                         : "" };
  out +=
      "$envy_script=&{\r\n$t=[Text.Encoding]::UTF8.GetString([Convert]::"
      "FromBase64String('" +
      base64(script) + "'))\r\n";
  if (check) {
    out +=
        "$e=$null;$n=[Parser]::ParseInput($t,[ref]$null,[ref]$e)\r\n"
        "if(!$e.Count){\r\n"
        "  $o=[Collections.Generic.List[int]]::new()\r\n"
        "  foreach($s in $n.FindAll({param($x)$q=$x.Parent\r\n"
        "    if(!($x -is [StatementAst]-and($q -is [NamedBlockAst]-or "
        "$q -is [StatementBlockAst]))){return $false}\r\n"
        "    for(;$q;$q=$q.Parent){if($q -is [TypeDefinitionAst]-or "
        "$q -is [DataStatementAst]){return $false}}\r\n"
        "    $true},$true)){$o.Add($s.Extent.EndOffset)}\r\n"
        "  $o.Sort()\r\n"
        "  for($i=$o.Count-1;$i -ge 0;$i--){\r\n"
        "    $t=$t.Insert($o[$i],';if($global:LASTEXITCODE){exit "
        "$global:LASTEXITCODE}')}\r\n"
        "}\r\n";
  }
  out += "[scriptblock]::Create($t)\r\n}\r\nif(!$envy_script){exit 1}\r\n";
  if (command) {
    out +=
        "$envy_args=&{\r\n"
        "$v='';for($i=0;$null -ne($c=[Environment]::GetEnvironmentVariable("
        "'ENVY_COMMAND_ARGS'+$i));$i++){\r\n"
        "  $v+=$c;[Environment]::SetEnvironmentVariable('ENVY_COMMAND_ARGS'+$i,$null)}\r\n"
        "$p=$v.Split(':');$a=[string[]]::new([Math]::Max(0,$p.Count-1))\r\n"
        "for($i=1;$i -lt $p.Count;$i++){\r\n"
        "  "
        "$a[$i-1]=[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($p[$i]))}"
        "\r\n"
        ",$a}\r\n"
        "& $envy_script @envy_args\r\n";
  } else {
    out += "& $envy_script\r\n";
  }
  return out + "exit 0\r\n";
}

std::filesystem::path create_temp_script(std::string_view script,
                                         shell_run_cfg const &inv) {
  wchar_t temp_dir[MAX_PATH + 1];
  DWORD const dir_len{ ::GetTempPathW(MAX_PATH, temp_dir) };
  if (dir_len == 0 || dir_len > MAX_PATH) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "GetTempPathW failed" });
  }

  // Generate unique filename directly without GetTempFileNameW to avoid zero-byte file
  // creation that can trigger sharing violations from antivirus/indexers
  static std::atomic<uint64_t> counter{ 0 };
  DWORD const pid{ ::GetCurrentProcessId() };
  ULONGLONG const tick{ ::GetTickCount64() };
  uint64_t const seq{ counter.fetch_add(1, std::memory_order_relaxed) };

  // Determine extension based on shell type
  std::wstring ext{ envy::visit(
      match{
          [](shell_choice const &shell_cfg) -> std::wstring {
            return shell_cfg == shell_choice::powershell ? L".ps1" : L".cmd";
          },
          [](custom_shell_file const &shell_cfg) -> std::wstring {
            return utf8_to_wstring(shell_cfg.ext);
          },
          [](custom_shell_inline const &) -> std::wstring {
            return L".tmp";  // Generic extension for inline mode temp files
          },
      },
      inv.shell) };

  std::wstring const filename{ L"env" + std::to_wstring(pid) + L"_" +
                               std::to_wstring(tick) + L"_" + std::to_wstring(seq) + ext };
  std::filesystem::path script_path{ std::wstring{ temp_dir } + filename };

  // Create file with retry on sharing violation
  HANDLE file{ INVALID_HANDLE_VALUE };
  for (int retry{ 0 }; retry < 3; ++retry) {
    file = ::CreateFileW(script_path.c_str(),
                         GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_DELETE,
                         nullptr,
                         CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL,
                         nullptr);
    if (file != INVALID_HANDLE_VALUE) { break; }

    DWORD const err{ ::GetLastError() };
    if ((err == ERROR_SHARING_VIOLATION || err == ERROR_FILE_EXISTS) && retry < 2) {
      ::Sleep(10);  // Brief wait before retry
      continue;
    }
    throw_system_error(err, std::system_category(), { "CreateFileW failed" });
  }
  handle_closer file_guard{ file };

  // cmd.exe reads UTF-8 natively from Windows 10 build 17134; custom shells get the
  // script's bytes as is.
  std::string const content{ envy::visit(
      match{ [&](shell_choice const &shell_cfg) {
              return shell_cfg == shell_choice::powershell
                         ? build_powershell_script_contents(script, inv.check, false)
                         : shell_cmd_script(script, inv.check);
            },
             [&](custom_shell_file const &) { return std::string{ script }; },
             [&](custom_shell_inline const &) { return std::string{ script }; } },
      inv.shell) };
  DWORD written{ 0 };
  if (!content.empty() && (!::WriteFile(file_guard.get(),
                                        content.data(),
                                        static_cast<DWORD>(content.size()),
                                        &written,
                                        nullptr) ||
                           written != content.size())) {
    throw_system_error(::GetLastError(), std::system_category(), { "WriteFile failed" });
  }

  if (!::FlushFileBuffers(file_guard.get())) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "FlushFileBuffers failed" });
  }

  return script_path;
}

std::vector<wchar_t> build_environment_block(shell_env_t const &env) {
  // Inherit parent when no overrides.
  if (env.empty()) { return {}; }

  // `env` is the child's whole environment, as on POSIX: a name it lacks stays unset.
  // Names are case-insensitive, so fold any two spellings of one into a single entry.
  shell_env_t merged;
  for (auto const &[override_key, override_value] : env) {
    // Find and replace existing entry case-insensitively
    auto it{ std::find_if(merged.begin(),
                          merged.end(),
                          [&override_key](auto const &entry) {
                            return ::_stricmp(entry.first.c_str(), override_key.c_str()) ==
                                   0;
                          }) };

    if (it != merged.end()) {
      // Replace existing entry (preserve override's case for key)
      merged.erase(it);
    }
    merged[override_key] = override_value;
  }

  std::vector<wchar_t> block{};
  for (auto const &[key, value] : merged) {
    std::wstring wkey{ utf8_to_wstring(key) };
    std::wstring wvalue{ utf8_to_wstring(value) };
    block.insert(block.end(), wkey.begin(), wkey.end());
    block.push_back(L'=');
    block.insert(block.end(), wvalue.begin(), wvalue.end());
    block.push_back(L'\0');
  }
  block.push_back(L'\0');
  return block;
}

struct pipe_state {
  HANDLE handle;
  shell_stream stream;
  std::string pending;
  size_t offset;
  bool closed;
};

void dispatch_line(std::string_view line, shell_stream stream, shell_run_cfg const &cfg) {
  if (!line.empty() && line.back() == '\r') { line.remove_suffix(1); }
  if (stream == shell_stream::std_out) {
    if (cfg.on_stdout_line) { cfg.on_stdout_line(line); }
  } else {
    if (cfg.on_stderr_line) { cfg.on_stderr_line(line); }
  }
  if (cfg.on_output_line) { cfg.on_output_line(line); }
}

// `scanned`: how much of `pending` is known to hold no undispatched newline.
void emit_complete_lines(pipe_state &pipe, size_t scanned, shell_run_cfg const &cfg) {
  size_t newline{ 0 };
  while ((newline = pipe.pending.find('\n', scanned)) != std::string::npos) {
    dispatch_line({ pipe.pending.data() + pipe.offset, newline - pipe.offset },
                  pipe.stream,
                  cfg);
    pipe.offset = scanned = newline + 1;
  }

  if (pipe.offset > kPipeBufferSize) {  // compact once the consumed prefix grows large
    pipe.pending.erase(0, pipe.offset);
    pipe.offset = 0;
  }
}

void close_pipe(pipe_state &pipe, shell_run_cfg const &cfg) {
  if (pipe.offset < pipe.pending.size()) {  // trailing partial line
    dispatch_line({ pipe.pending.data() + pipe.offset, pipe.pending.size() - pipe.offset },
                  pipe.stream,
                  cfg);
  }
  pipe.pending.clear();
  pipe.offset = 0;
  pipe.closed = true;
}

// Dispatches what the pipe holds on entry, never blocking; false at pipe EOF. Not "until
// empty": a chatty writer would hold up the exit check and the other pipe for good.
bool read_available(pipe_state &pipe, shell_run_cfg const &cfg, bool &read_any) {
  DWORD available{ 0 };
  if (!::PeekNamedPipe(pipe.handle, nullptr, 0, nullptr, &available, nullptr)) {
    DWORD const err{ ::GetLastError() };
    if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF) { return false; }
    throw_system_error(err, std::system_category(), { "PeekNamedPipe failed" });
  }

  std::array<char, kPipeBufferSize> buffer{};
  while (available > 0) {
    DWORD read_bytes{ 0 };
    DWORD const want{ static_cast<DWORD>(  // bounded, so ReadFile never blocks
        std::min<size_t>(available, buffer.size())) };
    if (!::ReadFile(pipe.handle, buffer.data(), want, &read_bytes, nullptr)) {
      DWORD const err{ ::GetLastError() };
      if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF) { return false; }
      throw_system_error(err, std::system_category(), { "ReadFile failed" });
    }
    if (read_bytes == 0) { return false; }

    read_any = true;
    available -= read_bytes;
    size_t const scanned{ pipe.pending.size() };
    pipe.pending.append(buffer.data(), read_bytes);
    emit_complete_lines(pipe, scanned, cfg);
  }
  return true;
}

// The child is gone; flush what is already buffered instead of waiting for EOF, which a
// surviving descendant holding an inherited write end would delay for its own lifetime.
void drain_after_exit(std::array<pipe_state, 2> &pipes, shell_run_cfg const &cfg) {
  bool inherited{ false };

  for (auto &pipe : pipes) {
    if (pipe.closed) { continue; }
    bool read_any{ false };
    inherited = read_available(pipe, cfg, read_any) || inherited;
    close_pipe(pipe, cfg);
  }

  if (inherited) {
    tui::debug(
        "shell: child exited with output pipes still held by a descendant; "
        "output written after this point is dropped");
  }
}

// One thread drains both pipes, stdout first, so causally ordered writes to the two
// streams reach the callbacks in that order - two readers raced and could invert them.
void stream_pipes(std::array<pipe_state, 2> &pipes,
                  HANDLE process,
                  shell_run_cfg const &cfg) {
  size_t closed_count{ 0 };

  while (closed_count < pipes.size()) {
    bool read_any{ false };
    for (auto &pipe : pipes) {
      if (pipe.closed || read_available(pipe, cfg, read_any)) { continue; }
      close_pipe(pipe, cfg);
      ++closed_count;
    }

    // Idle waits double as the exit check; a talkative child never pays for a sleep.
    // Pipe EOF means every writer let go, not that the child exited - watch for both.
    DWORD const wait_result{ ::WaitForSingleObject(process,
                                                   read_any ? 0 : kPipePollIntervalMs) };
    if (wait_result == WAIT_TIMEOUT) { continue; }
    if (wait_result != WAIT_OBJECT_0) {
      throw_system_error(::GetLastError(),
                         std::system_category(),
                         { "WaitForSingleObject failed" });
    }

    drain_after_exit(pipes, cfg);
    return;
  }
}

HANDLE inheritable_copy(HANDLE source) {
  HANDLE copy{ nullptr };
  if (!::DuplicateHandle(::GetCurrentProcess(),
                         source,
                         ::GetCurrentProcess(),
                         &copy,
                         0,
                         TRUE,
                         DUPLICATE_SAME_ACCESS)) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "DuplicateHandle failed" });
  }
  return copy;
}

// Only the write end is inheritable.
void make_output_pipe(handle_closer &read_end, handle_closer &write_end) {
  HANDLE read{ nullptr };
  HANDLE write{ nullptr };
  if (!::CreatePipe(&read, &write, nullptr, 0)) {
    throw_system_error(::GetLastError(), std::system_category(), { "CreatePipe failed" });
  }
  read_end.reset(read);
  handle_closer const original{ write };
  write_end.reset(inheritable_copy(write));
}

HANDLE open_child_stdin(bool interactive) {
  if (HANDLE const own{ interactive ? ::GetStdHandle(STD_INPUT_HANDLE) : nullptr };
      own && own != INVALID_HANDLE_VALUE) {
    return inheritable_copy(own);
  }
  HANDLE const null_in{ ::CreateFileW(L"NUL",
                                      GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr,
                                      OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL,
                                      nullptr) };
  if (null_in == INVALID_HANDLE_VALUE) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "CreateFileW NUL failed" });
  }
  handle_closer const opened{ null_in };
  return inheritable_copy(null_in);
}

shell_result child_result(HANDLE process) {
  DWORD exit_code{ 0 };
  if (!::GetExitCodeProcess(process, &exit_code)) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "GetExitCodeProcess failed" });
  }

  return { .exit_code = static_cast<int>(exit_code), .signal = std::nullopt };
}

std::wstring quote_arg(std::wstring_view arg) {
  // Windows command-line quoting: wrap in quotes if empty, or holding spaces or quotes
  if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring_view::npos) {
    return std::wstring{ arg };
  }

  std::wstring result{ L"\"" };
  for (size_t i{ 0 }; i < arg.size(); ++i) {
    size_t backslash_count{ 0 };
    while (i < arg.size() && arg[i] == L'\\') {
      ++backslash_count;
      ++i;
    }

    if (i == arg.size()) {
      // Backslashes at end of string: double them before closing quote
      result.append(backslash_count * 2, L'\\');
      break;
    } else if (arg[i] == L'"') {
      // Backslashes before quote: double them, then escape the quote
      result.append(backslash_count * 2 + 1, L'\\');
      result.push_back(L'"');
    } else {
      // Normal backslashes: keep as-is
      result.append(backslash_count, L'\\');
      result.push_back(arg[i]);
    }
  }
  result.push_back(L'"');
  return result;
}

std::wstring system_dir() {
  std::wstring dir(MAX_PATH, L'\0');
  UINT const n{ ::GetSystemDirectoryW(dir.data(), MAX_PATH) };
  dir.resize(n);
  return dir;
}

// Windows PowerShell 5.1 by full path, which every phase and COMMANDS string runs under.
std::wstring powershell_exe() {
  return system_dir() + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
}

// -NoProfile: skip user profiles for consistent, fast startup. The script path follows.
constexpr std::array<std::string_view, 6> kPowershellFlags{
  "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File"
};

std::wstring build_command_line_builtin(shell_choice shell,
                                        std::filesystem::path const &script_path,
                                        bool interactive) {
  // By full path: a bare name would search the cwd, which may be a project's bin dir.
  std::wstring const quoted{ L"\"" + script_path.wstring() + L"\"" };
  if (shell != shell_choice::powershell) {
    return L"\"" + system_dir() + L"\\cmd.exe\" /D /V:OFF /S /C \"" + quoted + L"\"";
  }
  std::wstring line{ L"\"" + powershell_exe() + L"\"" };
  for (std::string_view const flag : kPowershellFlags) {
    if (interactive && flag == "-NonInteractive") { continue; }  // it fails Read-Host
    line.push_back(L' ');
    line.append(flag.begin(), flag.end());
  }
  return line + L" " + quoted;
}

std::wstring build_command_line_custom(custom_shell_file const &shell,
                                       std::filesystem::path const &script_path) {
  std::wstring command{};
  for (size_t i{ 0 }; i < shell.argv.size(); ++i) {
    if (i > 0) { command.push_back(L' '); }
    command.append(quote_arg(utf8_to_wstring(shell.argv[i])));
  }
  // Append script path as final argument
  command.push_back(L' ');
  command.append(quote_arg(script_path.wstring()));
  return command;
}

std::wstring build_command_line_custom(custom_shell_inline const &shell,
                                       std::string_view script_content) {
  std::wstring command{};
  for (size_t i{ 0 }; i < shell.argv.size(); ++i) {
    if (i > 0) { command.push_back(L' '); }
    command.append(quote_arg(utf8_to_wstring(shell.argv[i])));
  }
  // Append script content as final argument
  command.push_back(L' ');
  command.append(quote_arg(utf8_to_wstring(std::string{ script_content })));
  return command;
}

// One argument as cmd reads it and as the native program a batch hands %* to parses it:
// quotes doubled, backslashes doubled before any quote. /c has no escape for %, so each is
// followed by a substring of %cd% that is empty, and names no variable (needs /e:on).
std::wstring quote_arg_cmd(std::wstring_view arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\"&|<>^(),;=!%") == std::wstring_view::npos) {
    return std::wstring{ arg };
  }
  std::wstring out{ L"\"" };
  size_t backslashes{ 0 };
  for (wchar_t const c : arg) {
    if (c == L'\\') {
      ++backslashes;
      out.push_back(c);
      continue;
    }
    if (c == L'"') {
      out.append(backslashes, L'\\').append(L"\"\"");
    } else if (c == L'%') {
      out.append(L"%%cd:~,%");
    } else {
      out.push_back(c);
    }
    backslashes = 0;
  }
  out.append(backslashes, L'\\').push_back(L'"');  // `dir with space\` stays one argument
  return out;
}

std::wstring ascii_lower(std::wstring s) {
  for (wchar_t &c : s) { c = (c >= L'A' && c <= L'Z') ? wchar_t(c - L'A' + L'a') : c; }
  return s;
}

// What CreateProcess takes to run `program` with argv's rest.
struct launch_line {
  std::wstring application;
  std::vector<wchar_t> command_line;
};

launch_line make_launch_line(std::filesystem::path const &program,
                             std::vector<std::string> const &argv) {
  // CreateProcess runs a .bat by quietly starting cmd.exe with the line as given, which
  // lets an argument's & or | split it. Starting cmd.exe here quotes for cmd's rules.
  std::wstring const ext{ ascii_lower(program.extension().wstring()) };
  bool const batch{ ext == L".bat" || ext == L".cmd" };
  auto const quote{ [batch](std::wstring_view a) {
    return batch ? quote_arg_cmd(a) : quote_arg(a);
  } };
  std::wstring line{ batch ? L"cmd.exe /d /e:on /v:off /s /c \"" : L"" };
  line.append(quote(program.wstring()));
  for (size_t i{ 1 }; i < argv.size(); ++i) {
    line.push_back(L' ');
    line.append(quote(utf8_to_wstring(argv[i])));
  }
  if (batch) { line.push_back(L'"'); }
  // Not %ComSpec%: a replacement shell quotes differently.
  return { .application = batch ? system_dir() + L"\\cmd.exe" : program.wstring(),
           .command_line = { line.c_str(), line.c_str() + line.size() + 1 } };
}

std::string getenv_utf8(wchar_t const *name) {
  DWORD const n{ ::GetEnvironmentVariableW(name, nullptr, 0) };
  if (n == 0) { return {}; }
  std::wstring value(n, L'\0');
  DWORD const got{ ::GetEnvironmentVariableW(name, value.data(), n) };
  value.resize(got);
  return wstring_to_utf8(value);
}

// The child owns Ctrl-C: it decides whether to stop, and its exit code is ours. Without
// this, envy's own handler exits 130 underneath a tool that is still cleaning up.
BOOL WINAPI leave_ctrl_to_child(DWORD type) {
  return type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT ? TRUE : FALSE;
}

// A child with three handles for its stdio and no others, as envy's POSIX path closes
// every descriptor above stderr. bInheritHandles alone passes every inheritable handle in
// the process. CRT and iostream opens are inheritable, so that includes a sibling's
// half-written download, an archive mid-extract, and another shell's pipe. The child holds
// them until it exits. Until then a rename, delete, or share-read open of such a file
// fails with a sharing violation (#401), and the pipe stays open.
struct child_spec {
  wchar_t const *application;  // null: the command line's first word
  std::vector<wchar_t> command_line;
  shell_env_t const &env;
  std::optional<std::filesystem::path> cwd;
  std::array<HANDLE, 3> stdio;  // in, out, err; each inheritable
  bool console;                 // envy's own, for a child that may use it
  bool detached;                // `group` gets a job of all it starts
};

void start_child(child_spec spec, handle_closer &process, handle_closer &group) {
  // Mutable for CreateProcessW (LPVOID), as the command line is.
  std::vector<wchar_t> env_block{ build_environment_block(spec.env) };

  proc_attribute_list const attrs{ 1 };
  if (!::UpdateProcThreadAttribute(attrs.get(),
                                   0,
                                   PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   spec.stdio.data(),
                                   sizeof(spec.stdio),
                                   nullptr,
                                   nullptr)) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "UpdateProcThreadAttribute failed" });
  }

  STARTUPINFOEXW six{};
  six.StartupInfo.cb = sizeof(six);
  six.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
  six.StartupInfo.hStdInput = spec.stdio[0];
  six.StartupInfo.hStdOutput = spec.stdio[1];
  six.StartupInfo.hStdError = spec.stdio[2];
  six.lpAttributeList = attrs.get();

  std::string const shown{ wstring_to_utf8(spec.command_line.data()) };
  PROCESS_INFORMATION pi{};
  BOOL const created{ ::CreateProcessW(
      spec.application,
      spec.command_line.data(),
      nullptr,
      nullptr,
      TRUE,
      CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT |
          (spec.console ? 0 : CREATE_NO_WINDOW),  // which would hide envy's console
      env_block.empty() ? nullptr : env_block.data(),
      spec.cwd ? spec.cwd->c_str() : nullptr,
      &six.StartupInfo,
      &pi) };
  if (!created) {
    DWORD const err{ ::GetLastError() };  // before the message's own calls change it
    throw_system_error(
        err,
        std::system_category(),
        { "cannot run ", shown, spec.cwd ? " in " + spec.cwd->string() : std::string{} });
  }

  process.reset(pi.hProcess);
  handle_closer const thread{ pi.hThread };

  // Whatever a detached child starts, so that its failure can take all of it down.
  if (spec.detached) { group.reset(::CreateJobObjectW(nullptr, nullptr)); }

  // Both before it runs: a process it had already started would be in neither. The first
  // ends with envy.
  for (HANDLE const job : { g_job_object, group.get() }) {
    if (job && !::AssignProcessToJobObject(job, process.get())) {
      tui::warn("what this script starts may outlive it: %s",
                std::system_category().message(::GetLastError()).c_str());
    }
  }
  if (::ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
    DWORD const err{ ::GetLastError() };
    ::TerminateProcess(process.get(), 1);
    throw_system_error(err, std::system_category(), { "cannot start ", shown });
  }
}

std::wstring unique_pipe_name() {
  static std::atomic<unsigned> serial{ 0 };
  return L"\\\\.\\pipe\\envy-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
         std::to_wstring(serial++);
}

// A pipe with one end overlapped, so a wait on it can time out; CreatePipe's can't be.
void make_talk_pipe(handle_closer &ours, handle_closer &childs, bool child_reads) {
  constexpr DWORD kBuffer{ 1 << 16 };
  std::wstring const name{ unique_pipe_name() };
  HANDLE const own{ ::CreateNamedPipeW(
      name.c_str(),
      (child_reads ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) | FILE_FLAG_OVERLAPPED |
          FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS,
      1,
      kBuffer,
      kBuffer,
      0,
      nullptr) };
  if (own == INVALID_HANDLE_VALUE) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "CreateNamedPipeW failed" });
  }
  ours.reset(own);
  SECURITY_ATTRIBUTES inherit{ sizeof(inherit), nullptr, TRUE };
  HANDLE const other{ ::CreateFileW(name.c_str(),
                                    child_reads ? GENERIC_READ : GENERIC_WRITE,
                                    0,
                                    &inherit,
                                    OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL,
                                    nullptr) };
  if (other == INVALID_HANDLE_VALUE) {
    throw_system_error(::GetLastError(), std::system_category(), { "cannot open a pipe" });
  }
  childs.reset(other);
}

// Runs one ReadFile or WriteFile on an overlapped `pipe`, and returns its error; `moved`
// gets its byte count. Throws timed_out if it is not done within `patience`.
DWORD transfer(HANDLE pipe,
               std::chrono::milliseconds patience,
               DWORD &moved,
               function_ref<BOOL(OVERLAPPED *)> start) {
  handle_closer const done{ ::CreateEventW(nullptr, TRUE, FALSE, nullptr) };
  if (!done.get()) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "CreateEventW failed" });
  }
  OVERLAPPED op{};
  op.hEvent = done.get();
  if (!start(&op)) {
    if (DWORD const err{ ::GetLastError() }; err != ERROR_IO_PENDING) { return err; }
    if (::WaitForSingleObject(done.get(), static_cast<DWORD>(patience.count())) !=
        WAIT_OBJECT_0) {
      ::CancelIoEx(pipe, &op);
      ::GetOverlappedResult(pipe, &op, &moved, TRUE);  // `op` is in use until it ends
      throw_system_error(static_cast<int>(std::errc::timed_out),
                         std::generic_category(),
                         { "pipe" });
    }
  }
  return ::GetOverlappedResult(pipe, &op, &moved, FALSE) ? DWORD{ ERROR_SUCCESS }
                                                         : ::GetLastError();
}

}  // namespace

shell_command shell_builtin_command(shell_choice /*shell*/,
                                    std::string_view script,
                                    std::string_view name,
                                    std::vector<std::string> const &args,
                                    std::filesystem::path const &script_dir,
                                    shell_env_t const &run_env) {
  // Only envy sets these, and the wrapper drops them before the script runs, so one set
  // already is someone else's: reading it corrupts the args; dropping it breaks its owner.
  constexpr std::string_view kArgsVar{ "ENVY_COMMAND_ARGS" };
  std::vector<std::string> held;
  for (auto const &[var, _] : run_env) {
    std::string_view const n{ var };
    if (n.size() > kArgsVar.size() &&
        util_iequals_ascii(n.substr(0, kArgsVar.size()), kArgsVar) &&
        std::ranges::all_of(n.substr(kArgsVar.size()),
                            [](char c) { return c >= '0' && c <= '9'; })) {
      held.push_back(var);
    }
  }
  if (!held.empty()) {
    util_sort(held);
    throw_runtime_error(
        { "COMMANDS[\"",
          name,
          "\"]: the environment already sets ",
          util_join(held),
          ", which envy reserves to pass a PowerShell command its args; unset ",
          held.size() == 1 ? "it" : "them" });
  }

  // _wputenv_s holds at most 32766 UTF-16 units a value, so the args come in chunks.
  constexpr size_t kChunk{ 32000 };
  std::string joined{ "a" };
  for (auto const &arg : args) { joined += ":" + base64(arg); }
  shell_env_t env;
  for (size_t i{ 0 }, at{ 0 }; at < joined.size(); ++i, at += kChunk) {
    env[std::string{ kArgsVar } + std::to_string(i)] = joined.substr(at, kChunk);
  }
  std::vector<std::string> argv{ wstring_to_utf8(powershell_exe()) };
  argv.insert(argv.end(), kPowershellFlags.begin(), kPowershellFlags.end());
  argv.push_back(util_path_to_utf8(
      shell_script_file(build_powershell_script_contents(script, true, true),
                        ".ps1",
                        script_dir)));
  return { .argv = std::move(argv), .env = std::move(env) };
}

int shell_exec(std::vector<std::string> const &argv) {
  if (argv.empty()) { throw std::invalid_argument("shell_exec: empty argv"); }

  // PATHEXT always applies, the cwd first for a bare name, as _spawnvp and cmd search:
  // `gradlew` is gradlew.bat, never the POSIX script beside it.
  std::filesystem::path const program{ [&] {
    std::filesystem::path const named{ utf8_to_wstring(argv[0]) };
    bool const bare{ !named.has_parent_path() };
    std::string const where{ bare ? ".;" + getenv_utf8(L"PATH")
                                  : named.parent_path().string() };
    if (auto found{ shell_find_executable(named.filename().string(), where) }) {
      return *found;
    }
    if (bare) { throw_runtime_error({ "exec ", argv[0], ": not found on PATH" }); }
    return named;  // CreateProcess names what is wrong with it
  }() };

  auto line{ make_launch_line(program, argv) };  // UTF-8: plan_run converts main's argv

  ::SetConsoleCtrlHandler(leave_ctrl_to_child, TRUE);

  // Environment and stdio inherited, as reexec's child gets them.
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!::CreateProcessW(line.application.c_str(),
                        line.command_line.data(),
                        nullptr,
                        nullptr,
                        TRUE,
                        0,
                        nullptr,
                        nullptr,
                        &si,
                        &pi)) {
    throw_system_error(::GetLastError(), std::system_category(), { "exec ", argv[0] });
  }
  handle_closer const process{ pi.hProcess };
  handle_closer const thread{ pi.hThread };

  ::WaitForSingleObject(process.get(), INFINITE);
  DWORD code{ 1 };
  if (!::GetExitCodeProcess(process.get(), &code)) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "GetExitCodeProcess failed" });
  }
  return static_cast<int>(code);
}

void shell_init() {
  g_job_object = ::CreateJobObjectW(nullptr, nullptr);
  if (!g_job_object) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "Failed to create job object for child process management" });
  }

  JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
  info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;

  if (!::SetInformationJobObject(g_job_object,
                                 JobObjectExtendedLimitInformation,
                                 &info,
                                 sizeof(info))) {
    DWORD const err{ ::GetLastError() };
    ::CloseHandle(g_job_object);
    g_job_object = NULL;
    throw_system_error(err, std::system_category(), { "Failed to configure job object" });
  }
}

shell_env_t shell_getenv() {
  shell_env_t env{};
  LPWCH block{ ::GetEnvironmentStringsW() };
  if (!block) { return env; }

  auto const free_block = [](LPWCH ptr) { ::FreeEnvironmentStringsW(ptr); };
  std::unique_ptr<wchar_t, decltype(free_block)> guard{ block, free_block };

  for (wchar_t const *entry{ block }; *entry != L'\0'; entry += wcslen(entry) + 1) {
    std::wstring_view const view{ entry };
    size_t const sep{ view.find(L'=') };
    if (sep == std::wstring_view::npos || sep == 0) { continue; }
    std::wstring const key{ view.substr(0, sep) };
    std::wstring const value{ view.substr(sep + 1) };
    env[wstring_to_utf8(key)] = wstring_to_utf8(value);
  }

  return env;
}

shell_result shell_run(std::string_view script, shell_run_cfg const &cfg) {
  std::filesystem::path const script_path{ create_temp_script(script, cfg) };
  scoped_path_cleanup cleanup{ script_path };

  bool const interactive{ cfg.terminal == shell_terminal::INTERACTIVE };
  bool const piped{ !interactive || cfg.on_output_line || cfg.on_stdout_line ||
                    cfg.on_stderr_line };

  handle_closer stdout_read_end, stdout_write_end, stderr_read_end, stderr_write_end;
  if (piped) {
    make_output_pipe(stdout_read_end, stdout_write_end);
    make_output_pipe(stderr_read_end, stderr_write_end);
  } else {  // both to stderr: envy's stdout is its own
    stdout_write_end.reset(inheritable_copy(::GetStdHandle(STD_ERROR_HANDLE)));
    stderr_write_end.reset(inheritable_copy(::GetStdHandle(STD_ERROR_HANDLE)));
  }
  handle_closer stdin_handle{ open_child_stdin(interactive) };

  std::wstring const command_line{ envy::visit(
      match{
          [&](shell_choice const &shell_cfg) -> std::wstring {
            return build_command_line_builtin(shell_cfg, script_path, interactive);
          },
          [&script_path](custom_shell_file const &shell_cfg) -> std::wstring {
            return build_command_line_custom(shell_cfg, script_path);
          },
          [&script](custom_shell_inline const &shell_cfg) -> std::wstring {
            return build_command_line_custom(shell_cfg, script);
          },
      },
      cfg.shell) };
  handle_closer process, group;
  start_child(
      { .application = nullptr,
        .command_line = { command_line.c_str(),
                          command_line.c_str() + command_line.size() + 1 },
        .env = cfg.env,
        .cwd = cfg.cwd,
        .stdio = { stdin_handle.get(), stdout_write_end.get(), stderr_write_end.get() },
        .console = interactive,
        .detached = cfg.terminal == shell_terminal::DETACHED },
      process,
      group);

  // Parent no longer needs these handles
  stdin_handle.reset();
  stdout_write_end.reset();
  stderr_write_end.reset();

  std::array<pipe_state, 2> pipes{
    pipe_state{ stdout_read_end.get(), shell_stream::std_out, {}, 0, false },
    pipe_state{ stderr_read_end.get(), shell_stream::std_err, {}, 0, false },
  };

  try {
    if (piped) { stream_pipes(pipes, process.get(), cfg); }
    if (::WaitForSingleObject(process.get(), INFINITE) != WAIT_OBJECT_0) {
      throw_system_error(::GetLastError(),
                         std::system_category(),
                         { "WaitForSingleObject failed" });
    }
  } catch (...) {  // a throwing callback leaves the pipes undrained; do not wait on that
    ::TerminateProcess(process.get(), 1);
    if (group.get()) { ::TerminateJobObject(group.get(), 1); }
    ::WaitForSingleObject(process.get(), INFINITE);
    throw;
  }

  shell_result const result{ child_result(process.get()) };
  if (result.exit_code != 0 && group.get()) { ::TerminateJobObject(group.get(), 1); }
  return result;
}

namespace {

// tmpfile() is documented to use the drive's root, which not every user can write.
file_ptr_t open_temp_file() {
  auto const beside{ std::filesystem::temp_directory_path() / "envy" };
  for (int attempt{ 0 }; attempt < 64; ++attempt) {  // x: never what is already there
    file_ptr_t file{ ::_wfsopen(util_temp_sibling(beside).c_str(),
                                L"w+bxTD",  // D: gone once closed
                                _SH_DENYNO) };
    if (file || errno != EEXIST) { return file; }
  }
  return {};
}

}  // namespace

struct shell_pipe::impl {
  handle_closer process, group, in, out;  // envy's ends of the pipes
};

shell_pipe::shell_pipe(std::vector<std::string> const &argv, shell_env_t const &env)
    : stderr_{ open_temp_file() }, m{ std::make_unique<impl>() } {
  if (!stderr_) {
    throw_system_error(errno, std::generic_category(), { "cannot create a temp file" });
  }
  handle_closer in, out;
  make_talk_pipe(m->in, in, true);
  make_talk_pipe(m->out, out, false);
  handle_closer const err{ inheritable_copy(
      reinterpret_cast<HANDLE>(::_get_osfhandle(::_fileno(stderr_.get())))) };
  auto line{ make_launch_line(utf8_to_wstring(argv.at(0)), argv) };
  start_child({ .application = line.application.c_str(),
                .command_line = std::move(line.command_line),
                .env = env,
                .cwd = std::nullopt,
                .stdio = { in.get(), out.get(), err.get() },
                .console = false,
                .detached = true },
              m->process,
              m->group);
}

shell_pipe::~shell_pipe() {
  if (!m->process.get()) { return; }
  ::TerminateProcess(m->process.get(), 1);
  if (m->group.get()) { ::TerminateJobObject(m->group.get(), 1); }
  ::WaitForSingleObject(m->process.get(), INFINITE);
}

size_t shell_pipe::read(char *to, size_t size, std::chrono::milliseconds patience) {
  for (;;) {
    DWORD got{ 0 };
    DWORD const err{ transfer(m->out.get(), patience, got, [&](OVERLAPPED *op) {
      return ::ReadFile(m->out.get(),
                        to,
                        static_cast<DWORD>(std::min<size_t>(size, 1 << 20)),
                        nullptr,
                        op);
    }) };
    if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF) { return 0; }
    if (err != ERROR_SUCCESS) {
      throw_system_error(err, std::system_category(), { "ReadFile failed" });
    }
    if (got > 0) { return got; }  // 0: someone wrote nothing, which is no end
  }
}

void shell_pipe::write(std::string_view bytes, std::chrono::milliseconds patience) {
  while (!bytes.empty()) {
    DWORD put{ 0 };
    DWORD const err{ transfer(m->in.get(), patience, put, [&](OVERLAPPED *op) {
      return ::WriteFile(m->in.get(),
                         bytes.data(),
                         static_cast<DWORD>(std::min<size_t>(bytes.size(), 1 << 20)),
                         nullptr,
                         op);
    }) };
    if (err != ERROR_SUCCESS) {
      throw_system_error(err, std::system_category(), { "WriteFile failed" });
    }
    bytes.remove_prefix(put);
  }
}

std::optional<int> shell_pipe::finish(std::chrono::milliseconds grace) {
  m->in.reset();
  m->out.reset();
  return ::WaitForSingleObject(m->process.get(), static_cast<DWORD>(grace.count())) ==
                 WAIT_OBJECT_0
             ? std::optional{ child_result(m->process.get()).exit_code }
             : std::nullopt;
}

}  // namespace envy

#endif  // _WIN32
