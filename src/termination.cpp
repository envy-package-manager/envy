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

bool termination_in_background() { return false; }

void termination_block_signals() {}  // the console's handler has a thread to itself

// Nothing here deletes these early: Windows refuses to while a download or a script is
// open.
std::filesystem::path termination_list_temp(function_ref<std::filesystem::path()> create,
                                            temp_slot *&) {
  return create();
}

void termination_unlist_temp(temp_slot *) {}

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
#include <iterator>
#include <memory>
#include <string>
#include <system_error>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <libproc.h>
#include <mach/vm_inherit.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/proc_info.h>
#elif defined(__linux__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

namespace envy {

struct live_script::slot {
  std::atomic<bool> used{ false };
  std::atomic<bool> detached{ false };
  std::atomic<pid_t> child{ 0 };  // 0: none; kForking: about to exist
};

enum class temp_state : int { FREE, CREATING, LISTED };

struct temp_slot {
  std::atomic<temp_state> state{ temp_state::FREE };
  char path[PATH_MAX]{};
};

namespace {

constexpr pid_t kForking{ -1 };
constexpr std::size_t kMaxLiveScripts{ 512 };
constexpr std::size_t kMaxTemps{ 1024 };
constexpr std::size_t kMaxProcesses{ 16384 };  // on the machine; more go unseen
constexpr int kStepMs{ 10 };
constexpr int kGraceMs{ 2000 };   // for a host script to clean up after itself
constexpr int kKilledMs{ 1000 };  // for a SIGKILL to land: its target may be mid-write

static_assert(std::atomic<pid_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<temp_state>::is_always_lock_free);

using slot = live_script::slot;
#if defined(__APPLE__) && defined(__x86_64__)
constexpr std::size_t kPage{ 4096 };  // ld aligns nothing further there
#else
constexpr std::size_t kPage{ 16384 };
#endif
struct alignas(kPage) slot_pages {  // whole pages: macOS's watcher shares them
  std::array<slot, kMaxLiveScripts> slots;
};
constinit slot_pages s_pages{};
constinit auto &s_slots{ s_pages.slots };
constinit std::array<temp_slot, kMaxTemps> s_temps{};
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

// Waits out another thread's step, which no signal interrupts: it has them all blocked.
template <typename T>
T settled(std::atomic<T> const &value, T pending) {
  for (int i{ 0 }; i < 1000 && value.load() == pending; ++i) { sleep_ms(1); }
  return value.load();
}

struct process {
  pid_t pid, parent, group, session;
};

// Every process on the machine at one look, zombies aside: in a container without an init
// an orphan stays one for good.
struct process_table {
  process list[kMaxProcesses];
  std::size_t size;
#if defined(__APPLE__)
  pid_t pids[kMaxProcesses];
#endif

  bool read() {  // false: this system won't say
    size = 0;
#if defined(__APPLE__)
    int const bytes{ ::proc_listpids(PROC_ALL_PIDS, 0, pids, sizeof(pids)) };
    for (int i{ 0 }; i < bytes / static_cast<int>(sizeof(pid_t)); ++i) {
      proc_bsdshortinfo info;  // nothing, for a zombie
      if (::proc_pidinfo(pids[i], PROC_PIDT_SHORTBSDINFO, 0, &info, sizeof(info)) !=
          sizeof(info)) {
        continue;
      }
      list[size++] = { .pid = pids[i],
                       .parent = static_cast<pid_t>(info.pbsi_ppid),
                       .group = static_cast<pid_t>(info.pbsi_pgid),
                       .session = ::getsid(pids[i]) };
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
    int const dir{ ::open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
    if (dir == -1) { return false; }
    alignas(entry) char buf[4096];
    for (long got; (got = ::syscall(SYS_getdents64, dir, buf, sizeof(buf))) > 0;) {
      for (long at{ 0 }; at < got;) {
        auto const *const e{ reinterpret_cast<entry const *>(buf + at) };
        at += e->reclen;
        if (size < kMaxProcesses && read_stat(e->name, list[size])) { ++size; }
      }
    }
    ::close(dir);
#endif
    return size != 0;
  }

  process const *begin() const { return list; }
  process const *end() const { return list + size; }

 private:
#if defined(__linux__)
  // `name` is a pid in decimal, or something else in /proc.
  static bool read_stat(char const *name, process &out) {
    if (*name < '1' || *name > '9') { return false; }
    char path[64]{ "/proc/" };
    std::strncat(path, name, 32);
    std::strcat(path, "/stat");
    int const fd{ ::open(path, O_RDONLY | O_CLOEXEC) };
    if (fd == -1) { return false; }
    char stat[512];
    ssize_t const got{ ::read(fd, stat, sizeof(stat) - 1) };
    ::close(fd);
    stat[std::max<ssize_t>(got, 0)] = '\0';
    char const *at{ std::strrchr(stat, ')') };  // "pid (comm) S ppid pgrp session ..."
    if (!at || std::strlen(at) < 5 || at[2] == 'Z' || at[2] == 'X') { return false; }
    auto const number{ [](char const *&p) {
      pid_t n{ 0 };
      for (; *p >= '0' && *p <= '9'; ++p) { n = n * 10 + (*p - '0'); }
      if (*p == ' ') { ++p; }
      return n;
    } };
    at += 4;
    out.pid = number(name);
    out.parent = number(at);
    out.group = number(at);
    out.session = number(at);
    return true;
  }
#endif
};

struct pid_set {
  pid_t pids[4096];
  std::size_t size;

  bool has(pid_t pid) const { return std::find(pids, pids + size, pid) != pids + size; }

  bool add(pid_t pid) {  // true if it is new; never init, nor kill()'s 0 and -1
    if (pid <= 1 || size == std::size(pids) || has(pid)) { return false; }
    pids[size++] = pid;
    return true;
  }
};

struct kin {
  pid_t session, group;
};
constinit kin s_watched{};  // envy's, in the watcher, which is in neither

// Scripts envy means to end, with all they started. A process is found by descent; once a
// parent's death has cut that, by the session or group it leads or was put in.
struct script_tree {
  pid_set running;
  pid_set groups;  // and sessions: none is envy's own

  void add(slot const &s, pid_t child) {
    running.add(child);
    if (s.detached.load()) { groups.add(child); }
  }

  bool find(process_table const &table) {  // true if anything is new
    pid_t const envy{ ::getpid() };
    auto const [session,
                group]{ s_watched.session ? s_watched : kin{ ::getsid(0), ::getpgrp() } };
    bool grew{ false };
    for (bool again{ true }; again; grew = grew || again) {
      again = false;
      for (auto const &p : table) {
        bool const known{ running.has(p.pid) };
        if (p.pid == envy || !(known || running.has(p.parent) || groups.has(p.session) ||
                               groups.has(p.group))) {
          continue;
        }
        bool const added{ !known && running.add(p.pid) };
        bool const led{ p.session != session ? groups.add(p.session)
                        : p.group != group   ? groups.add(p.group)
                                             : false };
        again = again || added || led;
      }
    }
    running.size = static_cast<std::size_t>(  // the dead go: their ids may be reused
        std::remove_if(running.pids,
                       running.pids + running.size,
                       [&](pid_t pid) {
                         return std::none_of(table.begin(), table.end(), [&](auto &p) {
                           return p.pid == pid;
                         });
                       }) -
        running.pids);
    return grew;
  }

  bool signal(int sig) const {  // false if it may signal none of them, as with sudo's
    bool sent{ false };
    for (std::size_t i{ 0 }; i < running.size; ++i) {
      sent = ::kill(running.pids[i], sig) == 0 || sent;
    }
    return sent;
  }

  bool signal_all(int sig) const {  // a group too, for what a look has not shown yet
    for (std::size_t i{ 0 }; i < groups.size; ++i) { ::killpg(groups.pids[i], sig); }
    return signal(sig);
  }

  // Kills what is running; false if it could do nothing more. Stopped first: macOS signals
  // a group one by one, and a shell it has yet to reach starts another command meanwhile.
  bool kill(process_table &table) {
    if (running.size == 0 && groups.size == 0) { return false; }
    bool looked{ false };
    for (int i{ 0 }; i < 100; ++i) {
      signal_all(SIGSTOP);
      sleep_ms(1);
      looked = table.read();
      if (!looked || !find(table)) { break; }
    }
    return signal_all(SIGKILL) && looked;
  }
};

constinit process_table s_table{};  // the handler's own: too big for a signal stack
constinit script_tree s_phases{};
constinit script_tree s_hosts{};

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
  for (auto const &s : s_slots) {
    if (!s.used.load()) { continue; }
    if (pid_t const child{ settled(s.child, kForking) }; child > 0) {
      (s.detached.load() ? s_phases : s_hosts).add(s, child);
    }
  }

  bool told{ false };
  bool const wait_first{ terminal_told_them(sig) };
  long const start{ now_ms() };
  for (long ms{ 0 }; ms < kGraceMs + kKilledMs; ms = now_ms() - start) {
    bool const phases{ ms < kKilledMs && s_phases.kill(s_table) };
    if (ms < kGraceMs) {
      if (s_hosts.running.size != 0 && s_table.read()) { s_hosts.find(s_table); }
      if (!told && (!wait_first || ms >= kGraceMs / 2)) {
        told = true;
        s_hosts.signal(sig);
        s_hosts.signal(SIGCONT);  // after Ctrl-Z, nothing else would wake one to hear it
      }
    }
    bool const hosts{ ms < kGraceMs ? s_hosts.running.size != 0 : s_hosts.kill(s_table) };
    if (!phases && !hosts) { return; }
    sleep_ms(kStepMs);
  }
}

// Again for the directories the files were in, and for what the other threads, which run
// on, made meanwhile; until they are gone, or hold only what no one listed.
void remove_temps() {
  for (int pass{ 0 }, idle{ 0 }; pass < 100 && idle < 3; ++pass, ++idle) {
    bool full{ false };
    for (auto const &s : s_temps) {
      if (settled(s.state, temp_state::CREATING) != temp_state::LISTED) { continue; }
      if (::rmdir(s.path) == 0 || (errno == ENOTDIR && ::unlink(s.path) == 0)) {
        idle = -1;
      } else if (errno == ENOTEMPTY || errno == EEXIST) {
        full = true;
      }
    }
    if (!full) { return; }
  }
}

void on_ending_signal(int sig) {
  if (s_dying.exchange(true)) { park(); }  // another thread got here first
  end_scripts(sig);
  tui::pause_from_signal();
  remove_temps();
  ::_exit(128 + sig);
}

void on_terminal_stop(int sig) {
  static constinit std::atomic<bool> s_stopping{ false };
  static constinit process_table s_stop_table{};
  static constinit script_tree s_stopped{};
  int const saved_errno{ errno };
  if (s_stopping.exchange(true)) { return; }  // another thread is about to stop envy

  s_stopped.running.size = s_stopped.groups.size = 0;
  for (auto const &s : s_slots) {  // the terminal stopped only envy's own group
    if (!s.used.load() || !s.detached.load()) { continue; }
    if (pid_t const child{ s.child.load() }; child > 0) { s_stopped.add(s, child); }
  }
  if (s_stopped.running.size != 0 && s_stop_table.read()) { s_stopped.find(s_stop_table); }
  s_stopped.signal_all(SIGSTOP);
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
  s_stopped.signal_all(SIGCONT);
  s_stopping.store(false);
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

// For a step the handler has to see whole: it must not run on top of this thread.
class signals_blocked : unmovable {
 public:
  signals_blocked() {
    sigset_t all;
    sigfillset(&all);
    ::pthread_sigmask(SIG_SETMASK, &all, &before_);
  }
  ~signals_blocked() { ::pthread_sigmask(SIG_SETMASK, &before_, nullptr); }

 private:
  sigset_t before_;
};

// Until `tree` is gone, or SIGKILL has had long enough to show it won't be.
void end_tree(script_tree &tree, process_table &table) {
  for (long const end{ now_ms() + kKilledMs }; tree.kill(table) && now_ms() < end;) {}
}

#if defined(__APPLE__)
// SIGKILL runs no handler, and macOS can't tie a script's life to envy's. So a process of
// its own, all signals blocked, waits for envy to end, then kills what the slots name. It
// writes a byte to `ready` once nothing that ends envy can end it or go unseen.
[[noreturn]] void watch(pid_t envy, int ready) {
  s_watched = { ::getsid(0), ::getpgrp() };  // not a script's, though one may share them
  ::setsid();                                // a kill of envy's group or session misses it
  ::chdir("/");
  proc_fdinfo fds[1024];  // envy's: a reader of its output waits for every copy to close
  for (bool closed{ true }; closed;) {
    closed = false;
    int const bytes{ ::proc_pidinfo(::getpid(), PROC_PIDLISTFDS, 0, fds, sizeof(fds)) };
    for (int n{ 0 }; n < bytes / static_cast<int>(sizeof(*fds)); ++n) {
      closed = (fds[n].proc_fd != ready && ::close(fds[n].proc_fd) == 0) || closed;
    }
  }

  int const queue{ ::kqueue() };
  struct kevent end;  // NOTE_EXEC: a tool envy became, which left no script
  EV_SET(&end, envy, EVFILT_PROC, EV_ADD, NOTE_EXIT | NOTE_EXEC, 0, nullptr);
  if (::kevent(queue, &end, 1, nullptr, 0, nullptr) == -1 || ::write(ready, "", 1) != 1) {
    ::_exit(1);  // envy, if it is still there, starts no script
  }
  ::close(ready);
  while (::kevent(queue, nullptr, 0, &end, 1, nullptr) == -1 && errno == EINTR) {}

  for (auto const &s : s_slots) {
    if (!s.used.load()) { continue; }
    if (pid_t const child{ settled(s.child, kForking) }; child > 0) {
      s_phases.add(s, child);
    }
  }
  end_tree(s_phases, s_table);
  ::_exit(0);
}

// Returns once it watches. Throws if it can't: a script must not start without it.
void start_watcher() {
  int ready[2];
  if (::minherit(&s_pages, sizeof(s_pages), VM_INHERIT_SHARE) == -1 ||
      ::pipe(ready) == -1) {
    throw_system_error(errno, std::generic_category(), { "can't watch over scripts" });
  }
  pid_t const envy{ ::getpid() };
  pid_t const between{ ::fork() };
  if (between == 0) {  // so that the watcher is no child of a tool envy becomes
    if (::fork() == 0) { watch(envy, ready[1]); }
    ::_exit(0);
  }
  ::close(ready[1]);
  char byte;
  ssize_t got;
  while ((got = ::read(ready[0], &byte, 1)) == -1 && errno == EINTR) {}  // 0: none is left
  ::close(ready[0]);
  while (between > 0 && ::waitpid(between, nullptr, 0) == -1 && errno == EINTR) {}
  if (got != 1) {
    throw_runtime_error({ "can't start the process that watches scripts" });
  }
}
#endif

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

bool termination_in_background() {
  return std::ranges::any_of(s_handled, [](handled_signal const &h) {
    return h.sig == SIGINT && h.inherited.sa_handler == SIG_IGN;
  });
}

void termination_block_signals() {
  sigset_t handled;
  sigemptyset(&handled);
  for (auto const &h : s_handled) { sigaddset(&handled, h.sig); }
  ::pthread_sigmask(SIG_BLOCK, &handled, nullptr);
}

std::filesystem::path termination_list_temp(function_ref<std::filesystem::path()> create,
                                            temp_slot *&listed) {
  signals_blocked const quiet;
  temp_slot *slot{ nullptr };
  for (auto &s : s_temps) {
    auto free{ temp_state::FREE };
    if (s.state.compare_exchange_strong(free, temp_state::CREATING)) {
      slot = &s;
      break;
    }
  }
  auto const settle{ [&](temp_state state) {
    if (slot) { slot->state.store(state); }
  } };
  if (s_dying.load()) {  // or the handler, past this slot already, would miss the file
    settle(temp_state::FREE);
    park();
  }

  try {
    auto path{ create() };
    std::error_code ec;
    auto const native{ std::filesystem::absolute(path, ec).native() };
    bool const fits{ !ec && !path.empty() && native.size() < PATH_MAX };
    if (slot && fits) {
      std::memcpy(slot->path, native.c_str(), native.size() + 1);
      listed = slot;
    }
    settle(fits ? temp_state::LISTED : temp_state::FREE);
    return path;
  } catch (...) {
    settle(temp_state::FREE);
    throw;
  }
}

void termination_unlist_temp(temp_slot *slot) {
  if (slot) { slot->state.store(temp_state::FREE); }
}

live_script::live_script() : slot_{ claim_slot() } {}

live_script::~live_script() {
  // The handler is killing scripts: returning would report one's death as its failure.
  if (s_dying.load()) { park(); }
  if (slot_.child.load() > 0) {
    kill();
    reap();
  }
  slot_.used.store(false);
}

pid_t live_script::fork(bool detached) {
  signals_blocked const quiet;  // until it is recorded
#if defined(__APPLE__)
  [[maybe_unused]] static bool const watched{ (start_watcher(), true) };
#endif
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
    ::signal(SIGINT, SIG_DFL);  // or termination_in_background sees envy's own `&` below
#if defined(__linux__)
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);         // reaches it when envy is SIGKILLed
    if (::getppid() != envy) { ::_exit(127); }  // it died before the line above
#elif defined(__APPLE__)
    slot_.child.store(::getpid());  // for the watcher, should envy die before it does
#endif
    if (detached) { ::setsid(); }
    return 0;
  }

  slot_.child.store(std::max(child, 0));
  return child;
}

void live_script::kill() {
  struct look {
    process_table table;
    script_tree tree;
  };
  auto const all{ std::make_unique<look>() };
  all->tree.add(slot_, slot_.child.load());
  end_tree(all->tree, all->table);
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
      throw_system_error(errno, std::generic_category(), { "waitid failed" });
    }
    if (exited()) { break; }
    if (!block) { return std::nullopt; }
  }

  if (s_dying.load()) { park(); }  // the handler killed it: this is no failure to report

  // While the zombie leader still holds the session's id.
  if (slot_.detached.load() && (info.si_code != CLD_EXITED || info.si_status != 0)) {
    kill();
  }
  return reap();
}

}  // namespace envy

#endif
