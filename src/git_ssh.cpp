#include "git_ssh.h"

#include "platform.h"
#include "shell.h"
#include "uri.h"
#include "util.h"

#include "git2.h"
#include "git2/sys/errors.h"
#include "git2/sys/transport.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace envy {
namespace {

using std::chrono::milliseconds;

// Reported to libgit2 as `klass`, which decides whether fetch_retrying tries again.
struct ssh_failure : std::runtime_error {
  ssh_failure(git_error_t klass, std::string const &what)
      : std::runtime_error{ what }, klass{ klass } {}
  git_error_t klass;
};

std::string env_or_empty(shell_env_t const &env, char const *name) {
#ifdef _WIN32  // where names match in any case, and PATH is spelled Path
  auto const it{ std::ranges::find_if(env, [&](auto const &e) {
    return util_iequals_ascii(e.first, name);
  }) };
#else
  auto const it{ env.find(name) };
#endif
  return it == env.end() ? std::string{} : it->second;
}

std::string configured_command(git_remote *remote) {
  git_repository *const repo{ git_remote_owner(remote) };  // null for git-resolve's
  git_config *raw{ nullptr };
  git_buf value{};
  if (repo ? git_repository_config(&raw, repo) : git_config_open_default(&raw)) {
    return {};
  }
  std::unique_ptr<git_config, decltype(&git_config_free)> const cfg{ raw,
                                                                     git_config_free };
  if (git_config_get_string_buf(&value, cfg.get(), "core.sshcommand")) { return {}; }
  std::string out{ value.ptr, value.size };
  git_buf_dispose(&value);
  return out;
}

#ifdef _WIN32

// Where Windows' own OpenSSH client and Git for Windows', which PATH often omits, install.
std::string install_dirs() {
  std::array<wchar_t, MAX_PATH> buf{};
  std::filesystem::path const system{
    std::wstring{ buf.data(), ::GetSystemDirectoryW(buf.data(), MAX_PATH) }
  };
  std::string dirs{ util_path_to_utf8(system / "OpenSSH") };
  for (HKEY const root : { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE }) {
    DWORD size{ sizeof(buf) };
    if (::RegGetValueW(root,
                       L"SOFTWARE\\GitForWindows",
                       L"InstallPath",
                       RRF_RT_REG_SZ,
                       nullptr,
                       buf.data(),
                       &size) == ERROR_SUCCESS) {
      dirs += ";" + util_path_to_utf8(std::filesystem::path{ buf.data() } / "usr" / "bin");
    }
  }
  return dirs;
}

constexpr char kInstallHint[]{
  "install it from an administrator's PowerShell: "
  "Add-WindowsCapability -Online -Name OpenSSH.Client~~~~0.0.1.0"
};

#else

std::string install_dirs() { return {}; }
constexpr char kInstallHint[]{ "install the OpenSSH client" };

#endif

std::string find_program(std::string const &name, std::string const &path) {
  auto const named{ util_path_from_utf8(name) };
  bool const bare{ !named.has_parent_path() };
  for (auto const &dirs : { bare ? path : util_path_to_utf8(named.parent_path()),
                            bare ? install_dirs() : std::string{} }) {
    if (auto const found{
            shell_find_executable(util_path_to_utf8(named.filename()), dirs) }) {
      return util_path_to_utf8(*found);
    }
  }
  throw ssh_failure{ GIT_ERROR_SSH,
                     "git over ssh runs `" + name + "`, which is not " +
                         (bare ? "on PATH" : "there") +
                         (name == "ssh" ? std::string{ ": " } + kInstallHint : "") };
}

// The first of these set, as git has it: GIT_SSH_COMMAND, core.sshCommand (each a command
// line), GIT_SSH (a program), else `ssh`.
std::vector<std::string> ssh_argv(git_remote *remote,
                                  git_ssh_target const &target,
                                  shell_env_t const &env,
                                  milliseconds connect) {
  std::string const path{ env_or_empty(env, "PATH") };
  std::string const command{ [&] {
    auto const set{ env_or_empty(env, "GIT_SSH_COMMAND") };
    return set.empty() ? configured_command(remote) : set;
  }() };

  auto argv{ git_ssh_words(command) };
  [[maybe_unused]] bool const commanded{ !argv.empty() };
  if (!commanded) {
    auto const set{ env_or_empty(env, "GIT_SSH") };
    argv = { set.empty() ? "ssh" : set };
  }
  std::string const program{ argv.front() };
#ifndef _WIN32  // which has no sh at hand: there the words must do
  if (commanded) { argv = { "/bin/sh", "-c", command + " \"$@\"", program }; }
#endif
  argv.front() = find_program(argv.front(), path);

  auto args{ git_ssh_args(program, target, connect) };
  argv.insert(argv.end(),
              std::make_move_iterator(args.begin()),
              std::make_move_iterator(args.end()));
  return argv;
}

milliseconds libgit2_timeout(git_libgit2_opt_t which) {
  int ms{ 0 };
  git_libgit2_opts(which, &ms);
  return milliseconds{ ms > 0 ? ms : 60'000 };
}

struct ssh_transport : git_smart_subtransport {
  struct stream_t : git_smart_subtransport_stream {
  } stream{};
  git_remote *remote{ nullptr };
  git_ssh_target target;
  std::unique_ptr<shell_pipe> ssh;
  milliseconds patience{ 0 };
  bool answered{ false };  // it has sent something
};

ssh_transport &self_of(git_smart_subtransport_stream *s) {
  return *static_cast<ssh_transport *>(s->subtransport);
}

// The pipe has ended. Returns if ssh did well; throws what it said if not.
void check_exit(ssh_transport &t) {
  constexpr milliseconds kGrace{ 5000 };
  auto const code{ t.ssh->finish(kGrace) };
  if (code == 0) { return; }

  auto said{ code ? t.ssh->errors() : std::string{} };
  std::erase(said, '\r');
  said.erase(said.find_last_not_of(" \t\n") + 1);
  if (said.empty()) {
    said = code ? "ssh exited with code " + std::to_string(*code)
                : std::string{ "ssh hung up but never exited" };
  }
  if (said.find("Host key verification failed") != std::string::npos) {
    said += "\nenvy never asks whether to trust a host: connect once with `ssh " +
            (t.target.port.empty() ? "" : "-p " + t.target.port + " ") + t.target.host +
            "` first";
  }
  if (t.answered || !code) { throw ssh_failure{ GIT_ERROR_NET, said }; }  // cut off
  if (code == 255 && !git_ssh_refused(said)) {  // ssh's own failure
    throw ssh_failure{ GIT_ERROR_NET,
                       "failed to connect to " + t.target.host + ": " + said };
  }
  throw ssh_failure{ GIT_ERROR_SSH, said };
}

// No exception crosses libgit2's frames: `body`'s becomes its error, with the class that
// says whether a retry could help.
int guarded(ssh_transport &t, function_ref<void()> body) noexcept {
  auto const fail{ [](git_error_t klass, char const *what) {
    git_error_set_str(klass, what);
    return -1;
  } };
  try {
    body();
    return 0;
  } catch (ssh_failure const &e) {
    return fail(e.klass, e.what());
  } catch (std::system_error const &e) {
    if (e.code() != std::errc::timed_out) { return fail(GIT_ERROR_OS, e.what()); }
    try {
      return fail(GIT_ERROR_NET,
                  ("timed out: " + t.target.host + " sent nothing for " +
                   std::to_string(t.patience.count()) + "ms")
                      .c_str());
    } catch (...) { return fail(GIT_ERROR_NET, "timed out"); }
  } catch (std::exception const &e) { return fail(GIT_ERROR_OS, e.what()); }
}

int stream_read(git_smart_subtransport_stream *s,
                char *buffer,
                size_t size,
                size_t *got) noexcept {
  auto &t{ self_of(s) };
  *got = 0;
  return guarded(t, [&] {
    *got = t.ssh->read(buffer, size, t.patience);
    if (*got == 0) { check_exit(t); }
    t.answered = t.answered || *got > 0;
  });
}

int stream_write(git_smart_subtransport_stream *s,
                 char const *data,
                 size_t size) noexcept {
  auto &t{ self_of(s) };
  std::string_view const bytes{ data, size };
  bool const goodbye{ bytes == "0000" };  // a lone flush: libgit2 is closing the stream
  if (goodbye) {  // its failure must not replace the error that ended the fetch
    try {
      t.ssh->write(bytes, milliseconds{ 0 });
    } catch (std::exception const &) {}
    return 0;
  }
  return guarded(t, [&] {
    try {
      t.ssh->write(bytes, t.patience);
    } catch (std::system_error const &e) {
      if (e.code() == std::errc::timed_out) { throw; }
      check_exit(t);  // it hung up; better why than that
      throw ssh_failure{ GIT_ERROR_NET, "ssh stopped reading" };
    }
  });
}

int transport_action(git_smart_subtransport_stream **out,
                     git_smart_subtransport *base,
                     char const *url,
                     git_smart_service_t action) noexcept {
  auto &t{ *static_cast<ssh_transport *>(base) };
  *out = &t.stream;
  if (action == GIT_SERVICE_UPLOADPACK && t.ssh) { return 0; }  // the one that listed refs
  return guarded(t, [&] {
    if (action != GIT_SERVICE_UPLOADPACK_LS) {
      throw ssh_failure{ GIT_ERROR_SSH, "envy only fetches over ssh" };
    }
    auto env{ shell_getenv() };
    env["SSH_ASKPASS_REQUIRE"] = "never";  // with no terminal, ssh would open a window
    t.target = git_ssh_parse(url);
    t.patience = libgit2_timeout(GIT_OPT_GET_SERVER_TIMEOUT);
    t.answered = false;
    t.ssh = std::make_unique<shell_pipe>(
        ssh_argv(t.remote,
                 t.target,
                 env,
                 libgit2_timeout(GIT_OPT_GET_SERVER_CONNECT_TIMEOUT)),
        env);
  });
}

int transport_close(git_smart_subtransport *base) noexcept {
  auto &t{ *static_cast<ssh_transport *>(base) };
  if (!t.ssh) { return 0; }
  try {
    t.ssh->finish(milliseconds{ 500 });  // it has heard the goodbye
  } catch (std::exception const &) {}    // or is ended here
  t.ssh.reset();
  return 0;
}

int make_transport(git_transport **out, git_remote *remote, void *) noexcept {
  git_smart_subtransport_definition definition{
    .callback =
        [](git_smart_subtransport **made, git_transport *, void *param) noexcept -> int {
      auto *const t{ new (std::nothrow) ssh_transport{} };
      if (!t) {
        git_error_set_oom();
        return -1;
      }
      t->action = transport_action;
      t->close = transport_close;
      t->free = [](git_smart_subtransport *base) noexcept {
        delete static_cast<ssh_transport *>(base);
      };
      t->stream.subtransport = t;
      t->stream.read = stream_read;
      t->stream.write = stream_write;
      t->stream.free = [](git_smart_subtransport_stream *) noexcept {};  // `t`'s own
      t->remote = static_cast<git_remote *>(param);
      *made = t;
      return 0;
    },
    .rpc = 0,
    .param = remote
  };
  return git_transport_smart(out, remote, &definition);
}

bool any_in(std::string_view text, std::string_view chars) {
  return text.find_first_of(chars) != std::string_view::npos;
}

}  // namespace

void git_ssh_register() {
  // libgit2 looks "host:path" up as ssh:// too.
  for (char const *const scheme : { "ssh", "git+ssh", "ssh+git" }) {
    if (git_transport_register(scheme, make_transport, nullptr)) {
      throw_runtime_error({ "cannot register the ssh transport" });
    }
  }
}

git_ssh_target git_ssh_parse(std::string_view url) {
  auto const scheme{ url.find("://") };
  bool const is_url{ scheme != std::string_view::npos };
  std::string const text{ is_url ? uri_percent_decode(url.substr(scheme + 3))
                                 : std::string{ url } };
  auto const refuse{ [&](char const *why) {
    throw ssh_failure{ GIT_ERROR_SSH,
                       "cannot fetch " + std::string{ url } + " over ssh: " + why };
  } };

  // [v6::address] keeps its colons to itself.
  auto const open{ text.find('[') };
  auto const close{ open == std::string::npos ? open : text.find(']', open) };
  bool const bracketed{ close != std::string::npos && open < text.find_first_of(":/") };
  auto const host_end{ text.find_first_of(is_url ? "/" : ":", bracketed ? close : 0) };
  if (host_end == std::string::npos) { refuse("it names no repository"); }

  git_ssh_target t{ .host = text.substr(0, host_end),
                    .port = {},
                    .path = text.substr(host_end + (is_url ? 0 : 1)) };
  if (bracketed) {
    // "[host:port]:path" gives an scp-style url a port.
    std::string const after{ t.host.substr(close + 1) };
    if ((open > 0 && text[open - 1] != '@') || (!after.empty() && after[0] != ':')) {
      refuse("its host has text around the brackets");
    }
    std::string inner{ text.substr(open + 1, close - open - 1) };
    if (!after.empty()) { t.port = after.substr(1); }
    if (auto const colon{ inner.find(':') };
        !is_url && colon != std::string::npos && colon == inner.rfind(':')) {
      t.port = inner.substr(colon + 1);
      inner.resize(colon);
    }
    t.host = text.substr(0, open) + inner;
  } else if (auto const colon{ t.host.rfind(':') }; is_url && colon != std::string::npos) {
    t.port = t.host.substr(colon + 1);
    t.host.resize(colon);
  }
  if (is_url && t.path.starts_with("/~")) { t.path.erase(0, 1); }  // someone's home

  constexpr std::string_view kControl{
    "\0\1\2\3\4\5\6\7\10\11\12\13\14\15\16\17\20\21\22\23\24\25\26\27\30\31\32\33\34\35\36"
    "\37\177",
    33
  };
  if (t.host.empty() || t.host.ends_with('@')) { refuse("it names no host"); }
  if (t.path.empty() || t.path == "/") { refuse("it names no repository"); }
  if (t.host.starts_with('-') || t.path.starts_with('-')) {
    refuse("a part of it reads as an option");
  }
  if (!std::ranges::all_of(t.port, [](char c) { return c >= '0' && c <= '9'; })) {
    refuse("its port is not a number");
  }
  // ~/.ssh/config may hand the host to a shell (ProxyCommand's %h, Match exec).
  if (any_in(t.host, " '`\"$;&<>|(){}") || any_in(t.host, kControl) ||
      any_in(t.path, kControl)) {
    refuse("it holds a character that has no place there");
  }
  return t;
}

std::vector<std::string> git_ssh_words(std::string_view command) {
  std::vector<std::string> words;
  bool within{ false };  // a word, which quotes alone can begin
  char quote{ '\0' };
  for (std::size_t i{ 0 }; i < command.size(); ++i) {
    char const c{ command[i] };
    if (!quote && (c == ' ' || c == '\t' || c == '\n')) {
      within = false;
      continue;
    }
    if (!within) { words.emplace_back(); }
    within = true;
    bool const escapes{ c == '\\' && quote != '\'' && i + 1 < command.size() &&
                        (!quote || any_in(command.substr(i + 1, 1), "\"\\$`")) };
    if (escapes) {
      words.back().push_back(command[++i]);
    } else if (quote ? c == quote : c == '\'' || c == '"') {
      quote = quote ? '\0' : c;
    } else {
      words.back().push_back(c);
    }
  }
  return words;
}

std::vector<std::string> git_ssh_args(std::string_view program,
                                      git_ssh_target const &target,
                                      milliseconds connect) {
  auto const name{ [&] {
    auto const base{ program.substr(program.find_last_of("/\\") + 1) };
    auto lower{ util_lower_ascii(base) };
    if (lower.ends_with(".exe")) { lower.resize(lower.size() - 4); }
    return lower;
  }() };
  bool const plink{ name == "plink" || name == "tortoiseplink" };

  std::vector<std::string> args;
  if (plink) {
    args = { "-ssh", "-batch" };
  } else if (name == "ssh") {  // what the user's own command says first wins
    auto const seconds{ std::chrono::ceil<std::chrono::seconds>(connect).count() };
    args = { "-Tx",
             "-oBatchMode=yes",
             "-oClearAllForwardings=yes",
             "-oControlMaster=no",  // use one, but don't become one that others outlive
             "-oConnectTimeout=" + std::to_string(seconds) };
  }
  if (!target.port.empty()) {
    args.insert(args.end(), { plink ? "-P" : "-p", target.port });
  }

  // The far end's shell reads the command: quoted as git quotes, with csh's ! too.
  std::string command{ "git-upload-pack '" };
  for (char const c : target.path) {
    if (c == '\'' || c == '!') {
      command.append("'\\").append(1, c).append("'");
    } else {
      command.push_back(c);
    }
  }
  args.insert(args.end(), { target.host, command + "'" });
  return args;
}

bool git_ssh_refused(std::string_view said) {
  constexpr std::array<std::string_view, 9> kAnswers{
    "ermission denied", "erification failed", "oo many authentication",
    "no matching",      "ad configuration",   "ad owner or permissions",
    "nknown option",    "llegal option",      "authentication methods available"
  };
  return std::ranges::any_of(kAnswers, [&](std::string_view answer) {
    return said.find(answer) != std::string_view::npos;
  });
}

}  // namespace envy
