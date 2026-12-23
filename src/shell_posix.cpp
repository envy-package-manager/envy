#if defined(_WIN32)
#error "shell_posix.cpp should not be compiled on Windows builds"
#else

#include "shell.h"
#include "platform.h"
#include "termination.h"

#include "tui.h"
#include "util.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/proc_info.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#endif

extern char **environ;

namespace envy {
namespace {

constexpr int kChildErrorExit{ 127 };
constexpr int kSignalExitBase{ 128 };
constexpr int kPollIntervalMs{ 100 };  // bounds how long child exit can go unnoticed
constexpr size_t kChunkSize{ 4096 };

class fd_cleanup {
 public:
  explicit fd_cleanup(int fd) : fd_{ fd } {}
  ~fd_cleanup() {
    if (fd_ == -1) { return; }
    close_fd();
  }

  fd_cleanup(fd_cleanup const &) = delete;
  fd_cleanup &operator=(fd_cleanup const &) = delete;
  fd_cleanup(fd_cleanup &&other) noexcept : fd_{ other.fd_ } { other.fd_ = -1; }

  fd_cleanup &operator=(fd_cleanup &&other) noexcept {
    if (this == &other) { return *this; }
    close_and_take(other);
    return *this;
  }

  int get() const { return fd_; }

  void release() {
    if (fd_ == -1) { return; }
    close_fd();
    fd_ = -1;
  }

 private:
  // No retry on EINTR: POSIX already released the fd, so a second close() could shut a
  // descriptor the kernel handed another thread meanwhile -- e.g. a live TLS socket.
  void close_fd() { ::close(fd_); }

  void close_and_take(fd_cleanup &other) {
    if (fd_ != -1) { close_fd(); }
    fd_ = other.fd_;
    other.fd_ = -1;
  }

  int fd_{ -1 };
};

std::vector<std::string> get_shell_argv(shell_choice choice) {
  switch (choice) {
    case shell_choice::bash:
      if (char const *bash_env{ ::getenv("BASH") }) { return { bash_env, "-e" }; }
      return { "/usr/bin/env", "bash", "-e" };

    case shell_choice::sh: return { "/bin/sh", "-e" };

    default: throw std::invalid_argument("shell_run: unsupported shell choice on POSIX");
  }
}

void write_all(int fd, char const *data, size_t size) {
  ssize_t remaining{ static_cast<ssize_t>(size) };
  while (remaining > 0) {
    ssize_t const written{ ::write(fd, data, remaining) };
    if (written == -1) {
      if (errno == EINTR) { continue; }
      throw_system_error(errno, std::generic_category(), { "write failed" });
    }
    remaining -= written;
    data += written;
  }
}

// The script on disk; `running` deletes it.
std::string create_temp_script(std::string_view script, live_script &running) {
  auto tmp_dir{ std::filesystem::temp_directory_path() };
  std::string pattern{ (tmp_dir / "envy-shell-XXXXXX").string() };

  std::vector<char> path_buffer{ pattern.begin(), pattern.end() };
  path_buffer.push_back('\0');

  int const fd{ ::mkstemp(path_buffer.data()) };
  if (fd == -1) {
    throw_system_error(errno, std::generic_category(), { "mkstemp failed" });
  }
  fd_cleanup fd_guard{ fd };
  running.set_file(path_buffer.data());

  std::string content{ script };
  if (!content.empty() && content.back() != '\n') { content.push_back('\n'); }

  write_all(fd_guard.get(), content.data(), content.size());

  if (::fchmod(fd_guard.get(), S_IRUSR | S_IWUSR | S_IXUSR) == -1) {
    throw_system_error(errno, std::generic_category(), { "fchmod failed" });
  }

  if (::fsync(fd_guard.get()) == -1) {
    throw_system_error(errno, std::generic_category(), { "fsync failed" });
  }

  return std::string{ path_buffer.data() };
}

struct pipe_state {
  fd_cleanup read_fd;
  shell_stream stream;
  std::string pending;
  bool closed;
};

void dispatch_line(pipe_state const &pipe,
                   std::string_view line,
                   shell_run_cfg const &cfg) {
  if (pipe.stream == shell_stream::std_out) {
    if (cfg.on_stdout_line) { cfg.on_stdout_line(line); }
  } else {
    if (cfg.on_stderr_line) { cfg.on_stderr_line(line); }
  }
  if (cfg.on_output_line) { cfg.on_output_line(line); }
}

// `scanned`: how much of `pending`'s start is known to hold no newline.
void emit_complete_lines(pipe_state &pipe, size_t scanned, shell_run_cfg const &cfg) {
  std::string_view const text{ pipe.pending };
  size_t line{ 0 };
  size_t end{ 0 };
  while ((end = text.find('\n', scanned)) != text.npos) {
    dispatch_line(pipe, text.substr(line, end - line), cfg);
    line = scanned = end + 1;
  }
  pipe.pending.erase(0, line);
}

void close_pipe(pipe_state &pipe, shell_run_cfg const &cfg) {
  if (!pipe.pending.empty()) {  // trailing partial line
    dispatch_line(pipe, pipe.pending, cfg);
    pipe.pending.clear();
  }
  pipe.closed = true;
}

// Waits for output, reads up to `limit` bytes of it and returns how many; 0 is EOF.
size_t read_pipe(pipe_state &pipe, size_t limit, shell_run_cfg const &cfg) {
  char chunk[kChunkSize];
  ssize_t got{ 0 };
  while ((got = ::read(pipe.read_fd.get(), chunk, std::min(limit, sizeof(chunk)))) == -1) {
    if (errno != EINTR) {
      throw_system_error(errno, std::generic_category(), { "read failed" });
    }
  }
  size_t const scanned{ pipe.pending.size() };
  pipe.pending.append(chunk, static_cast<size_t>(got));
  emit_complete_lines(pipe, scanned, cfg);
  return static_cast<size_t>(got);
}

shell_result to_result(int status) {
  if (WIFEXITED(status)) { return { .exit_code = WEXITSTATUS(status), .signal = {} }; }
  if (!WIFSIGNALED(status)) { return { .exit_code = status, .signal = {} }; }
  int const sig{ WTERMSIG(status) };
  return { .exit_code = kSignalExitBase + sig, .signal = sig };
}

// The child is gone; take what it left in the pipes. Neither EOF nor an empty pipe can be
// waited for: a descendant holding the write end may outlive it, writing all the while.
void drain_after_exit(std::vector<pipe_state> &pipes, shell_run_cfg const &cfg) {
  bool held{ false };
  for (auto &pipe : pipes) {
    if (pipe.closed) { continue; }
    int buffered{ 0 };
    if (::ioctl(pipe.read_fd.get(), FIONREAD, &buffered) == -1) {
      throw_system_error(errno, std::generic_category(), { "ioctl(FIONREAD) failed" });
    }
    for (size_t left{ static_cast<size_t>(buffered) }; left > 0;) {
      size_t const got{ read_pipe(pipe, left, cfg) };
      if (got == 0) { break; }
      left -= got;
    }
    pollfd writer{ .fd = pipe.read_fd.get(), .events = POLLIN, .revents = 0 };
    held = held || (::poll(&writer, 1, 0) != -1 && !(writer.revents & POLLHUP));
    close_pipe(pipe, cfg);
  }
  if (held) {
    tui::debug(
        "shell: child exited with output pipes still held by a descendant; "
        "output written after this point is dropped");
  }
}

shell_result stream_until_exit(std::vector<pipe_state> &pipes,
                               live_script &child,
                               shell_run_cfg const &cfg) {
  std::vector<pollfd> poll_fds;
  for (auto const &pipe : pipes) {
    poll_fds.push_back({ .fd = pipe.read_fd.get(), .events = POLLIN, .revents = 0 });
  }

  // Pipe EOF means every writer let go, not that the child exited - poll for exit too.
  while (!std::ranges::all_of(pipes, &pipe_state::closed)) {
    if (::poll(poll_fds.data(), static_cast<nfds_t>(poll_fds.size()), kPollIntervalMs) ==
        -1) {
      if (errno == EINTR) { continue; }
      throw_system_error(errno, std::generic_category(), { "poll failed" });
    }

    for (size_t i{ 0 }; i < pipes.size(); ++i) {
      short const revents{ poll_fds[i].revents };
      if (pipes[i].closed || revents == 0) { continue; }
      if (revents & (POLLERR | POLLNVAL)) {
        throw_runtime_error({ "poll failed on child pipe" });
      }
      if (read_pipe(pipes[i], kChunkSize, cfg) > 0) { continue; }
      close_pipe(pipes[i], cfg);
      poll_fds[i] = { .fd = -1, .events = 0, .revents = 0 };
    }

    if (auto const status{ child.wait(false) }) {
      drain_after_exit(pipes, cfg);
      return to_result(*status);
    }
  }
  return to_result(*child.wait(true));
}

// Runs in the forked child of a multithreaded parent: async-signal-safe calls only, so
// write(2) rather than perror, whose stdio lock may have died with another thread.
[[noreturn]] void child_fail(char const *what, char const *path) {
  char const *const why{ std::strerror(errno) };
  for (char const *part : { what, " ", path, ": ", why, "\n" }) {
    [[maybe_unused]] auto const n{ ::write(STDERR_FILENO, part, std::strlen(part)) };
  }
  _exit(kChildErrorExit);
}

// Closes, in the child, every descriptor past stdio: other workers' pipes, cache locks,
// downloads in flight. The parent allocates the fd list, since the child may not.
class inherited_fds {
 public:
  inherited_fds() {
#if defined(__APPLE__)
    int const bytes{ ::proc_pidinfo(::getpid(), PROC_PIDLISTFDS, 0, nullptr, 0) };
    list_.resize(static_cast<size_t>(std::max(bytes, 0)) / sizeof(proc_fdinfo) + kSlack);
#endif
  }

  void close_all() {  // in the child
#if defined(__APPLE__)
    // O(open fds): with a raised ulimit the blind loop below costs milliseconds.
    int const capacity{ static_cast<int>(list_.size() * sizeof(proc_fdinfo)) };
    int const bytes{
      ::proc_pidinfo(::getpid(), PROC_PIDLISTFDS, 0, list_.data(), capacity)
    };
    if (bytes > 0 && bytes < capacity) {  // a full buffer may have dropped some
      for (int i{ 0 }; i < bytes / static_cast<int>(sizeof(proc_fdinfo)); ++i) {
        if (list_[i].proc_fd > STDERR_FILENO) { ::close(list_[i].proc_fd); }
      }
      return;
    }
#elif defined(__linux__) && defined(SYS_close_range)
    if (::syscall(SYS_close_range, STDERR_FILENO + 1, ~0U, 0) == 0) { return; }
#endif
    for (int fd{ STDERR_FILENO + 1 }, n{ ::getdtablesize() }; fd < n; ++fd) {
      ::close(fd);
    }
  }

 private:
#if defined(__APPLE__)
  static constexpr size_t kSlack{ 64 };  // descriptors siblings open before the fork
  std::vector<proc_fdinfo> list_;
#endif
};

// The child's stdio: -1 for stdin is /dev/null; the parent's own for a descriptor equal to
// its target.
struct child_stdio {
  int in;
  int out;
  int err;
};

[[noreturn]] void exec_child_process(child_stdio stdio,
                                     inherited_fds &inherited,
                                     std::optional<std::filesystem::path> const &cwd,
                                     std::vector<char *> const &argv,
                                     std::vector<char *> const &envp) {
  if (stdio.in == -1 && (stdio.in = ::open("/dev/null", O_RDONLY)) == -1) {
    child_fail("cannot open", "/dev/null");
  }

  for (auto const &[src, dst] : { std::pair{ stdio.in, STDIN_FILENO },
                                  std::pair{ stdio.out, STDOUT_FILENO },
                                  std::pair{ stdio.err, STDERR_FILENO } }) {
    if (src != dst && ::dup2(src, dst) == -1) { child_fail("cannot redirect", "stdio"); }
  }

  inherited.close_all();  // the originals just duplicated go with the rest

  if (cwd && ::chdir(cwd->c_str()) == -1) { child_fail("cannot enter", cwd->c_str()); }

  platform::restore_open_file_limit();  // not sooner: a descriptor above it cannot be used
  ::execve(argv[0], argv.data(), envp.data());
  child_fail("cannot run", argv[0]);
}

struct output_pipe {
  fd_cleanup read_end;
  fd_cleanup write_end;
};

output_pipe make_pipe() {
  int fds[2];
  if (::pipe(fds) == -1) {
    throw_system_error(errno, std::generic_category(), { "pipe failed" });
  }
  return { fd_cleanup{ fds[0] }, fd_cleanup{ fds[1] } };
}

}  // namespace

shell_command shell_builtin_command(shell_choice shell,
                                    std::string_view script,
                                    std::string_view name,
                                    std::vector<std::string> const &args,
                                    std::filesystem::path const & /*script_dir*/,
                                    shell_env_t const & /*run_env*/) {
  auto argv{ get_shell_argv(shell) };
  argv.insert(argv.end(), { "-c", std::string{ script }, std::string{ name } });  // $0
  argv.insert(argv.end(), args.begin(), args.end());
  return { .argv = std::move(argv), .env = {} };
}

void shell_init() {
  // No-op on POSIX - no job object initialization needed
}

int shell_exec(std::vector<std::string> const &argv) {
  if (argv.empty()) { throw std::invalid_argument("shell_exec: empty argv"); }
  std::vector<char *> args;
  args.reserve(argv.size() + 1);
  for (auto const &a : argv) { args.push_back(const_cast<char *>(a.c_str())); }
  args.push_back(nullptr);
  termination_restore_inherited();
  platform::restore_open_file_limit();
  ::execvp(args[0], args.data());
  throw_runtime_error({ "exec ", argv[0], ": ", std::strerror(errno) });
}

shell_env_t shell_getenv() {
  shell_env_t env;
  if (!environ) { return env; }

  for (char **entry{ environ }; *entry != nullptr; ++entry) {
    std::string_view kv{ *entry };
    size_t const sep{ kv.find('=') };
    if (sep == std::string_view::npos) { continue; }
    std::string key{ kv.substr(0, sep) };
    std::string value{ kv.substr(sep + 1) };
    env[std::move(key)] = std::move(value);
  }

  return env;
}

shell_result shell_run(std::string_view script, shell_run_cfg const &cfg) {
  live_script child;
  std::string const script_path{ std::holds_alternative<custom_shell_inline>(cfg.shell)
                                     ? std::string{}
                                     : create_temp_script(script, child) };

  // Build argv based on shell type
  std::vector<std::string> argv_strings{ envy::visit(
      match{
          [&script_path](shell_choice const &shell_cfg) -> std::vector<std::string> {
            if (shell_cfg != shell_choice::bash && shell_cfg != shell_choice::sh) {
              throw std::invalid_argument(
                  "shell_run: POSIX only supports bash or sh built-in shells");
            }
            auto args{ get_shell_argv(shell_cfg) };
            args.push_back(script_path);
            return args;
          },
          [&script_path](custom_shell_file const &shell_cfg) -> std::vector<std::string> {
            auto result{ shell_cfg.argv };
            result.push_back(script_path);
            return result;
          },
          [&script](custom_shell_inline const &shell_cfg) -> std::vector<std::string> {
            auto result{ shell_cfg.argv };
            result.push_back(std::string{ script });
            return result;
          },
      },
      cfg.shell) };

  auto const [env_strings, envp]{ [&cfg] {
    std::vector<std::string> strings;
    std::vector<char *> pointers;
    strings.reserve(cfg.env.size());
    pointers.reserve(cfg.env.size() + 1);
    for (auto const &[key, value] : cfg.env) { strings.push_back(key + "=" + value); }
    for (auto &entry : strings) { pointers.push_back(entry.data()); }
    pointers.push_back(nullptr);
    return std::pair{ std::move(strings), std::move(pointers) };
  }() };

  bool const interactive{ cfg.terminal == shell_terminal::INTERACTIVE };
  bool const piped{ !interactive || cfg.on_output_line || cfg.on_stdout_line ||
                    cfg.on_stderr_line };
  std::optional<output_pipe> out, err;
  if (piped) {
    out.emplace(make_pipe());
    err.emplace(make_pipe());
  }

  // Built before the fork: the child may not allocate.
  std::vector<char *> argv;
  argv.reserve(argv_strings.size() + 1);
  for (auto &arg : argv_strings) { argv.push_back(arg.data()); }
  argv.push_back(nullptr);
  inherited_fds inherited;

  pid_t const pid{ child.fork(cfg.terminal == shell_terminal::DETACHED) };
  if (pid == -1) {
    throw_system_error(errno, std::generic_category(), { "fork failed" });
  }
  if (pid == 0) {  // unpiped output is all stderr: envy's stdout is its own
    exec_child_process({ .in = interactive ? STDIN_FILENO : -1,
                         .out = piped ? out->write_end.get() : STDERR_FILENO,
                         .err = piped ? err->write_end.get() : STDERR_FILENO },
                       inherited,
                       cfg.cwd,
                       argv,
                       envp);
  }

  std::vector<pipe_state> pipes;
  if (piped) {
    out->write_end.release();  // the child holds the only ones left
    err->write_end.release();
    pipes.push_back({ std::move(out->read_end), shell_stream::std_out, {}, false });
    pipes.push_back({ std::move(err->read_end), shell_stream::std_err, {}, false });
  }
  return stream_until_exit(pipes, child, cfg);
}

}  // namespace envy

#endif  // POSIX implementation
