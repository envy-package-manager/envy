#include "termination.h"

#include "tui.h"

#ifdef _WIN32

#include "platform.h"

namespace {

BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
  switch (ctrl_type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT: envy::tui::pause_from_signal(); ::ExitProcess(130);
    default: return FALSE;
  }
}

}  // namespace

namespace envy {

void termination_handler_install() { ::SetConsoleCtrlHandler(console_ctrl_handler, TRUE); }

void termination_restore_inherited() {}  // console handlers are never inherited

void termination_block_signals() {}  // the console's handler has a thread to itself

}  // namespace envy

#else  // POSIX

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <memory>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/proc_info.h>
#elif defined(__linux__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

namespace envy {

struct live_script::slot {
  std::atomic<bool> used{ false };
  std::atomic<bool> detached{ false };
  std::atomic<bool> has_file{ false };
  std::atomic<pid_t> child{ 0 };  // 0: none; kForking: about to exist
  char file[PATH_MAX]{};
};

namespace {

constexpr pid_t kForking{ -1 };
constexpr std::size_t kMaxLiveScripts{ 512 };
constexpr int kStepMs{ 10 };
constexpr int kGraceMs{ 2000 };  // for a host script to clean up after itself
constexpr int kKilledMs{ 200 };  // for a SIGKILL to land: its target may be mid-write

static_assert(std::atomic<pid_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);

using slot = live_script::slot;
constinit std::array<slot, kMaxLiveScripts> s_slots{};
constinit std::atomic<bool> s_dying{ false };  // set once, by the thread that ends envy

struct handled_signal {
  int sig;
  bool keep_ignored;  // one envy's parent ignored stays ignored
  void (*handler)(int);
  struct sigaction inherited;
};

// ---- Handler-safe from here: raw system calls, no allocation, no stdio. ----

void sleep_ms(long ms) {
  timespec const t{ .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000 };
  ::nanosleep(&t, nullptr);
}

long now_ms() {
  timespec t{};
  ::clock_gettime(CLOCK_MONOTONIC, &t);
  return static_cast<long>(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

[[noreturn]] void park() {
  for (;;) { ::pause(); }
}

#if defined(__linux__)
struct proc_stat {
  pid_t parent;  // 0: no such process
  char state;
};

// What /proc says of `name`, a pid in decimal or something that isn't one.
proc_stat read_proc_stat(char const *name) {
  if (*name < '1' || *name > '9') { return {}; }
  char path[64]{ "/proc/" };
  std::strncat(path, name, 32);
  std::strcat(path, "/stat");
  int const fd{ ::open(path, O_RDONLY | O_CLOEXEC) };
  if (fd == -1) { return {}; }
  char stat[512];
  ssize_t const got{ ::read(fd, stat, sizeof(stat) - 1) };
  ::close(fd);
  stat[std::max<ssize_t>(got, 0)] = '\0';
  char const *const name_end{ std::strrchr(stat, ')') };  // "pid (comm) S ppid ..."
  if (!name_end || std::strlen(name_end) < 5) { return {}; }
  pid_t parent{ 0 };
  for (char const *p{ name_end + 4 }; *p >= '0' && *p <= '9'; ++p) {
    parent = parent * 10 + (*p - '0');
  }
  return { .parent = parent, .state = name_end[2] };
}
#endif

// Not a zombie: in a container without an init, an orphan stays one for good.
bool running(pid_t pid) {
#if defined(__linux__)
  char digits[16]{};
  char *name{ digits + sizeof(digits) - 1 };
  for (; pid > 0; pid /= 10) { *--name = static_cast<char>('0' + pid % 10); }
  char const state{ read_proc_stat(name).state };
  return state != '\0' && state != 'Z' && state != 'X';
#else
  return ::kill(pid, 0) == 0 || errno != ESRCH;
#endif
}

struct pid_set {
  static constexpr std::size_t kCapacity{ 4096 };
  pid_t pids[kCapacity];
  std::size_t size;

  bool add(pid_t pid) {
    if (size == kCapacity || std::find(pids, pids + size, pid) != pids + size) {
      return false;
    }
    pids[size++] = pid;
    return true;
  }

  // Every process descended from a member. False once nothing new turns up.
  bool add_descendants() {
    std::size_t const before{ size };
#if defined(__APPLE__)
    for (std::size_t i{ 0 }; i < size && size < kCapacity; ++i) {  // reaches those it adds
      pid_t *const found{ pids + size };
      int const bytes{ ::proc_listpids(
          PROC_PPID_ONLY,
          static_cast<std::uint32_t>(pids[i]),
          found,
          static_cast<int>((kCapacity - size) * sizeof(pid_t))) };
      for (int k{ 0 }; k < bytes / static_cast<int>(sizeof(pid_t)); ++k) {
        if (found[k] > 0) { add(found[k]); }  // compacts over the ones already known
      }
    }
#elif defined(__linux__)
    // Not opendir, which allocates. The layout is getdents64(2)'s.
    struct entry {
      std::uint64_t ino;
      std::int64_t off;
      unsigned short reclen;
      unsigned char type;
      char name[1];
    };
    for (std::size_t seen{ size + 1 }; seen != size;) {  // until a pass adds none
      seen = size;
      int const dir{ ::open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
      if (dir == -1) { break; }
      alignas(entry) char buf[4096];
      for (long got; (got = ::syscall(SYS_getdents64, dir, buf, sizeof(buf))) > 0;) {
        for (long at{ 0 }; at < got;) {
          auto const *const e{ reinterpret_cast<entry const *>(buf + at) };
          at += e->reclen;
          pid_t const parent{ read_proc_stat(e->name).parent };
          if (parent == 0 || std::find(pids, pids + size, parent) == pids + size) {
            continue;
          }
          pid_t pid{ 0 };
          for (char const *p{ e->name }; *p; ++p) { pid = pid * 10 + (*p - '0'); }
          add(pid);
        }
      }
      ::close(dir);
    }
#endif
    return size != before;
  }

  void signal(int sig, std::size_t from = 0) const {
    for (std::size_t i{ from }; i < size; ++i) { ::kill(pids[i], sig); }
  }

  bool any_running() {  // forgets the dead, whose pids may be reused
    size = static_cast<std::size_t>(
        std::remove_if(pids, pids + size, [](pid_t p) { return !running(p); }) - pids);
    return size != 0;
  }

  // Stopped first, so that none forks a child the walk has already missed.
  void kill_all() {
    signal(SIGSTOP);
    for (std::size_t from{ size }; add_descendants(); from = size) {
      signal(SIGSTOP, from);
    }
    signal(SIGKILL);
  }
};

void signal_session(pid_t leader, int sig) {
  ::kill(leader, sig);  // forked but not yet leading a group of its own
  ::killpg(leader, sig);
}

// A slot's child, waiting out a fork another thread has under way.
pid_t settled_child(slot const &s) {
  for (int i{ 0 }; i < 1000 && s.child.load() == kForking; ++i) { sleep_ms(1); }
  return std::max(s.child.load(), 0);
}

// The terminal signals its whole foreground group for Ctrl-C and Ctrl-\, so the scripts
// that share it have probably heard. `kill -INT <envy>` looks the same from here.
bool terminal_told_them(int sig) {
  if (sig != SIGINT && sig != SIGQUIT) { return false; }
  int const tty{ ::open("/dev/tty", O_RDONLY | O_NOCTTY | O_CLOEXEC) };
  if (tty == -1) { return false; }
  bool const foreground{ ::tcgetpgrp(tty) == ::getpgrp() };
  ::close(tty);
  return foreground;
}

void end_scripts(int sig) {
  static pid_set sessions;  // static: too big for a signal stack, and run once
  static pid_set hosts;

  for (auto &s : s_slots) {
    if (!s.used.load()) { continue; }
    if (pid_t const child{ settled_child(s) }; child > 0) {
      if (s.detached.load()) {
        signal_session(child, SIGKILL);
        sessions.add(child);
      } else {
        hosts.add(child);
      }
    }
    if (s.has_file.load()) { ::unlink(s.file); }
  }

  bool told{ false };
  bool const wait_first{ terminal_told_them(sig) };
  long const start{ now_ms() };
  for (long ms{ 0 }; ms < kGraceMs; ms = now_ms() - start) {
    while (::waitpid(-1, nullptr, WNOHANG) > 0) {}  // a zombie would look alive
    hosts.add_descendants();
    if (!told && (!wait_first || ms >= kGraceMs / 2)) {
      told = true;
      hosts.signal(sig);
      hosts.signal(SIGCONT);  // after Ctrl-Z, nothing else would wake one to hear it
    }
    bool const session_left{ ms < kKilledMs &&
                             std::any_of(
                                 sessions.pids,
                                 sessions.pids + sessions.size,
                                 [](pid_t p) { return ::killpg(p, 0) == 0; }) };
    if (!hosts.any_running() && !session_left) { return; }
    sleep_ms(kStepMs);
  }
  hosts.kill_all();
}

void on_ending_signal(int sig) {
  if (s_dying.exchange(true)) { park(); }  // another thread got here first
  end_scripts(sig);
  tui::pause_from_signal();
  ::_exit(128 + sig);
}

void signal_sessions(int sig) {
  for (auto &s : s_slots) {
    if (!s.used.load() || !s.detached.load()) { continue; }
    if (pid_t const child{ s.child.load() }; child > 0) { signal_session(child, sig); }
  }
}

void on_terminal_stop(int sig) {
  int const saved_errno{ errno };
  signal_sessions(SIGSTOP);  // the terminal stopped only envy's own group
  tui::pause_from_signal();

  struct sigaction dfl{}, ours{};  // raised at its default, so the shell sees a plain stop
  dfl.sa_handler = SIG_DFL;
  sigemptyset(&dfl.sa_mask);
  ::sigaction(sig, &dfl, &ours);
  sigset_t only, before;
  sigemptyset(&only);
  sigaddset(&only, sig);
  ::pthread_sigmask(SIG_UNBLOCK, &only, &before);
  ::raise(sig);  // envy is stopped here until SIGCONT
  ::pthread_sigmask(SIG_SETMASK, &before, nullptr);
  ::sigaction(sig, &ours, nullptr);

  tui::resume_from_signal();
  signal_sessions(SIGCONT);
  errno = saved_errno;
}

// ---- Handler-safe to here. ----

handled_signal s_handled[]{
  { SIGHUP, true, on_ending_signal, {} },
  { SIGINT, false, on_ending_signal, {} },
  { SIGQUIT, true, on_ending_signal, {} },
  { SIGTERM, false, on_ending_signal, {} },
  { SIGTSTP, true, on_terminal_stop, {} },
  // libgit2/libcurl/libssh2 write to broken sockets; the default ends the process.
  { SIGPIPE, false, SIG_IGN, {} },
};

slot &claim_slot() {
  for (;; sleep_ms(kStepMs)) {
    for (auto &s : s_slots) {
      if (!s.used.load() && !s.used.exchange(true)) { return s; }
    }
  }
}

}  // namespace

void termination_handler_install() {
  for (auto &h : s_handled) {
    struct sigaction sa{};
    sa.sa_handler = h.handler;
    sa.sa_flags = SA_RESTART;  // a stop and continue interrupts no library's call
    sigfillset(&sa.sa_mask);
    ::sigaction(h.sig, &sa, &h.inherited);
    if (h.keep_ignored && h.inherited.sa_handler == SIG_IGN) {
      ::sigaction(h.sig, &h.inherited, nullptr);
    }
  }
}

void termination_restore_inherited() {
  for (auto const &h : s_handled) { ::sigaction(h.sig, &h.inherited, nullptr); }
}

void termination_block_signals() {
  sigset_t handled;
  sigemptyset(&handled);
  for (auto const &h : s_handled) { sigaddset(&handled, h.sig); }
  ::pthread_sigmask(SIG_BLOCK, &handled, nullptr);
}

live_script::live_script() : slot_{ claim_slot() } {}

live_script::~live_script() {
  // The handler is killing scripts: returning would report one's death as its failure.
  if (s_dying.load()) { park(); }
  if (slot_.child.load() > 0) {
    kill();
    reap();
  }
  if (slot_.has_file.exchange(false)) { ::unlink(slot_.file); }
  slot_.used.store(false);
}

void live_script::set_file(std::filesystem::path const &file) {
  std::string const &native{ file.native() };
  if (native.size() >= sizeof(slot_.file)) {
    throw_runtime_error({ "script path is too long: ", native });
  }
  std::memcpy(slot_.file, native.c_str(), native.size() + 1);
  slot_.has_file.store(true);
}

pid_t live_script::fork(bool detached) {
  sigset_t all, before;
  sigfillset(&all);
  ::pthread_sigmask(SIG_SETMASK, &all, &before);  // no handler here until it is recorded
  slot_.detached.store(detached);
  slot_.child.store(kForking);
  if (s_dying.load()) {
    slot_.child.store(0);
    park();
  }

  [[maybe_unused]] pid_t const envy{ ::getpid() };
  pid_t const child{ ::fork() };
  if (child == 0) {
    termination_restore_inherited();  // before any signal: envy's handler is not for here
#if defined(__linux__)
    // Reaches a script when envy is SIGKILLed; nothing does on macOS.
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (::getppid() != envy) { ::_exit(127); }  // it died before the line above
#endif
    if (detached) { ::setsid(); }
    ::pthread_sigmask(SIG_SETMASK, &before, nullptr);
    return 0;
  }

  int const error{ errno };
  slot_.child.store(std::max(child, 0));
  ::pthread_sigmask(SIG_SETMASK, &before, nullptr);
  errno = error;
  return child;
}

void live_script::kill() {
  pid_t const child{ slot_.child.load() };
  if (slot_.detached.load()) {
    signal_session(child, SIGKILL);
  } else {
    auto const tree{ std::make_unique<pid_set>() };
    tree->add(child);
    tree->kill_all();
  }
}

int live_script::reap() {
  pid_t const child{ slot_.child.exchange(0) };  // before its pid can be anyone else's
  int status{ 0 };
  while (::waitpid(child, &status, 0) == -1 && errno == EINTR) {}
  return status;
}

std::optional<int> live_script::wait(bool block) {
  pid_t const child{ slot_.child.load() };
  siginfo_t info{};
  int const options{ WEXITED | WNOWAIT | (block ? 0 : WNOHANG) };  // still a zombie after
  auto const exited{ [&] {  // macOS answers WEXITED for a stopped child too
    return info.si_pid != 0 && (info.si_code == CLD_EXITED || info.si_code == CLD_KILLED ||
                                info.si_code == CLD_DUMPED);
  } };
  for (;; sleep_ms(kStepMs)) {
    if (::waitid(P_PID, static_cast<id_t>(child), &info, options) == -1) {
      if (errno == EINTR) { continue; }
      if (s_dying.load()) { park(); }  // the handler reaped it
      throw_system_error(errno, std::generic_category(), { "waitid failed" });
    }
    if (exited()) { break; }
    if (!block) { return std::nullopt; }
  }

  bool const failed{ info.si_code != CLD_EXITED || info.si_status != 0 };
  bool const session{ slot_.detached.load() };
  if (failed && session) { kill(); }  // while the zombie leader still holds the group's id
  int const status{ reap() };
  for (long const end{ now_ms() + kKilledMs };
       failed && session && ::killpg(child, 0) == 0 && now_ms() < end;) {
    sleep_ms(1);
  }
  return status;
}

}  // namespace envy

#endif
