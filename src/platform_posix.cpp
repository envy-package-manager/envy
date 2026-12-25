#include "platform.h"
#include "util.h"

#include <dirent.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <libproc.h>
#include <mach-o/dyld.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/proc_info.h>
#endif

#ifdef __linux__
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

extern "C" char **environ;

namespace {

mode_t const s_umask{ [] {  // reading it sets it, for every thread: before there are any
  mode_t const inherited{ ::umask(0) };
  ::umask(inherited);
  return inherited;
}() };

rlimit s_inherited_files{};
bool s_files_raised{ false };

}  // namespace

// libarchive's umask(2) (cmake/deps/LibArchive.cmake), which it calls for every entry: a
// script another thread forked meanwhile ran, and made files, with mask 0.
extern "C" mode_t envy_umask(mode_t) { return s_umask; }

namespace envy::platform {

void raise_open_file_limit() {
  constexpr rlim_t kWanted{ 10240 };  // OPEN_MAX, the most macOS accepts
  if (::getrlimit(RLIMIT_NOFILE, &s_inherited_files) == -1) { return; }
  rlimit raised{ s_inherited_files };
  raised.rlim_cur = std::min(raised.rlim_max, kWanted);
  if (raised.rlim_cur <= s_inherited_files.rlim_cur) { return; }
  s_files_raised = ::setrlimit(RLIMIT_NOFILE, &raised) == 0;
}

void restore_open_file_limit() noexcept {
  if (s_files_raised) { ::setrlimit(RLIMIT_NOFILE, &s_inherited_files); }
}

// By what is open where the system says: with a raised limit the last loop takes
// milliseconds.
void close_fds_from(int first) noexcept {
#if defined(__APPLE__)
  proc_fdinfo fds[1024];
  for (;;) {
    int const bytes{ ::proc_pidinfo(::getpid(), PROC_PIDLISTFDS, 0, fds, sizeof(fds)) };
    if (bytes <= 0) { break; }
    bool closed{ false };
    for (int i{ 0 }; i < bytes / static_cast<int>(sizeof(*fds)); ++i) {
      closed = (fds[i].proc_fd >= first && ::close(fds[i].proc_fd) == 0) || closed;
    }
    if (!closed) { return; }
  }
#elif defined(__linux__) && defined(SYS_close_range)
  if (::syscall(SYS_close_range, first, ~0U, 0) == 0) { return; }
#endif
  for (int fd{ first }, n{ ::getdtablesize() }; fd < n; ++fd) { ::close(fd); }
}

struct file_lock::impl {
  int fd;
  std::mutex *path_mutex;  // owned by the s_lock_mutexes map
  std::filesystem::path lock_path;

  // POSIX file locks are per-process, not per-thread: multiple threads in the same process
  // can bypass the file lock and acquire it simultaneously. To ensure thread-level mutual
  // exclusion for file locks within a process, we use an in-process mutex per path.
  static std::mutex s_lock_map_mutex;
  static std::unordered_map<std::string, std::unique_ptr<std::mutex> > s_lock_mutexes;
};

std::mutex file_lock::impl::s_lock_map_mutex;
std::unordered_map<std::string, std::unique_ptr<std::mutex> >
    file_lock::impl::s_lock_mutexes;

file_lock::~file_lock() {
  if (impl_) {
    // Unlink while the fcntl lock is still held, then close. Unlinking after close
    // races: a waiter can acquire the released (now-stale) inode while a third
    // party re-creates the path and locks the fresh inode - two "holders". The
    // constructor's inode check below rejects the stale acquisition.
    std::error_code ec;  // Ignore errors - lock file may be deleted or inaccessible.
    std::filesystem::remove(impl_->lock_path, ec);
    ::close(impl_->fd);
    if (impl_->path_mutex) { impl_->path_mutex->unlock(); }
  }
}

file_lock::file_lock(file_lock &&) noexcept = default;
file_lock &file_lock::operator=(file_lock &&) noexcept = default;

file_lock::operator bool() const { return impl_ != nullptr; }

// Empty or relative is unset, per the XDG spec and the launchers: a relative root would
// move with the cwd (#448).
std::optional<std::filesystem::path> get_default_cache_root() {
  auto const absolute_env{ [](char const *name) -> char const * {
    char const *v{ std::getenv(name) };
    return v && *v == '/' ? v : nullptr;
  } };
#ifdef __APPLE__
  if (char const *home{ absolute_env("HOME") }) {
    return std::filesystem::path{ home } / "Library" / "Caches" / "envy";
  }
#else
  if (char const *xdg_cache{ absolute_env("XDG_CACHE_HOME") }) {
    return std::filesystem::path{ xdg_cache } / "envy";
  }
  if (char const *home{ absolute_env("HOME") }) {
    return std::filesystem::path{ home } / ".cache" / "envy";
  }
#endif
  return std::nullopt;
}

char const *get_default_cache_root_env_vars() {
#ifdef __APPLE__
  return "HOME";
#else
  return "XDG_CACHE_HOME or HOME";
#endif
}

std::filesystem::path get_exe_path() {
#ifdef __APPLE__
  uint32_t size{ 0 };
  _NSGetExecutablePath(nullptr, &size);
  std::vector<char> buf(size);
  if (_NSGetExecutablePath(buf.data(), &size) != 0) {
    throw_runtime_error({ "_NSGetExecutablePath failed" });
  }
  return std::filesystem::canonical(buf.data());
#else
  std::vector<char> buf(4096);
  ssize_t const len{ ::readlink("/proc/self/exe", buf.data(), buf.size() - 1) };
  if (len == -1) {
    throw_system_error(errno,
                       std::system_category(),
                       { "readlink /proc/self/exe failed" });
  }
  buf[static_cast<size_t>(len)] = '\0';
  return std::filesystem::path{ buf.data() };
#endif
}

void env_var_set(char const *name, char const *value) {
  if (name == nullptr || value == nullptr) {
    throw std::invalid_argument("env_var_set: null name or value");
  }

  if (::setenv(name, value, 1) != 0) {
    throw_runtime_error({ "env_var_set: failed to set ", name });
  }
}

void env_var_unset(char const *name) {
  if (name == nullptr) { throw std::invalid_argument("env_var_unset: null name"); }
  ::unsetenv(name);
}

file_lock::file_lock(std::filesystem::path const &path, contended_cb_t on_contended)
    : impl_{ acquire(path, true, on_contended) } {}

file_lock file_lock::try_acquire(std::filesystem::path const &path) {
  file_lock lock;
  lock.impl_ = acquire(path, false, {});
  return lock;
}

std::unique_ptr<file_lock::impl> file_lock::acquire(std::filesystem::path const &path,
                                                    bool wait,
                                                    contended_cb_t const &on_contended) {
  // Canonicalize path to ensure different representations of same path use same mutex
  std::string const canonical_key{
    std::filesystem::absolute(path).lexically_normal().string()
  };

  // Acquire in-process mutex for this lock path, ensure one thread per cache entry.
  // Blocked on outside the map mutex, so one held entry can't stall every other lock.
  std::mutex &path_mutex{ [&]() -> std::mutex & {
    std::lock_guard<std::mutex> lock(impl::s_lock_map_mutex);
    auto &mutex_ptr{ impl::s_lock_mutexes[canonical_key] };
    if (!mutex_ptr) { mutex_ptr = std::make_unique<std::mutex>(); }
    return *mutex_ptr;  // never erased, so the reference outlives the map lock
  }() };
  std::unique_lock<std::mutex> path_lock{ path_mutex, std::defer_lock };
  if (!wait && !path_lock.try_lock()) { return nullptr; }
  if (wait) { path_lock.lock(); }

  int fd{ -1 };
  for (;;) {
    fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0666);
    if (fd == -1) {
      throw_system_error(errno,
                         std::system_category(),
                         { "Failed to open lock file: ", path });
    }

    // Assign fields rather than use a designated initializer: struct flock's field
    // order differs across platforms (Linux vs BSD/macOS), so no single designator
    // order is portable (-Wreorder-init-list). Zero-init covers l_start/l_len/l_pid.
    struct flock fl{};
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;

    // Probe first: a refusal means another process holds the entry, so the wait below is
    // open-ended — the only kind worth announcing. The mutex above serializes threads of
    // this run, which the engine already keys apart, so it stays silent.
    if (::fcntl(fd, F_SETLK, &fl) == -1) {
      bool held{ errno == EAGAIN || errno == EACCES };
      if (held && !wait) {
        ::close(fd);
        return nullptr;
      }
      try {
        while (held && on_contended && on_contended()) {
          std::this_thread::sleep_for(std::chrono::milliseconds{ 100 });
          held = ::fcntl(fd, F_SETLK, &fl) == -1;
        }
      } catch (...) {
        ::close(fd);
        throw;
      }

      // The kernel's deadlock check treats each process as one owner, so two envys can
      // hit EDEADLK on a cycle no thread is in. No waiter here holds a lock: retry.
      while (::fcntl(fd, F_SETLKW, &fl) == -1) {
        int const err{ errno };
        if (err == EDEADLK) {
          std::this_thread::sleep_for(std::chrono::milliseconds{ 10 });
          continue;
        }
        ::close(fd);
        throw_system_error(err,
                           std::system_category(),
                           { "Failed to acquire exclusive lock: ", path });
      }
    }

    // A previous holder may have unlinked (or unlinked+recreated) the path while we
    // waited on its inode; a lock on an unlinked inode excludes nobody. Only accept
    // the lock if our fd still refers to the file currently at the path.
    struct stat fd_st{}, path_st{};
    if (::fstat(fd, &fd_st) == 0 && ::stat(path.c_str(), &path_st) == 0 &&
        fd_st.st_dev == path_st.st_dev && fd_st.st_ino == path_st.st_ino) {
      break;
    }
    ::close(fd);
  }

  return std::make_unique<impl>(impl{ .fd = fd,
                                      .path_mutex = path_lock.release(),  // stays locked
                                      .lock_path = path });
}

void atomic_rename(std::filesystem::path const &from, std::filesystem::path const &to) {
  if (::rename(from.c_str(), to.c_str()) != 0) {
    throw_system_error(errno,
                       std::system_category(),
                       { "Failed to rename ", from, " to ", to });
  }
}

std::filesystem::path create_unique_temp_file(std::string_view prefix) {
  auto pattern{ (std::filesystem::temp_directory_path() / std::string{ prefix }).string() +
                "-XXXXXX" };
  std::vector<char> buf(pattern.begin(), pattern.end());
  buf.push_back('\0');
  int const fd{ ::mkstemp(buf.data()) };
  if (fd == -1) {
    throw_system_error(errno, std::generic_category(), { "mkstemp failed" });
  }
  ::close(fd);
  return std::filesystem::path{ buf.data() };
}

std::filesystem::path create_unique_dir(std::filesystem::path const &parent,
                                        std::string_view prefix) {
  auto pattern{ (parent / std::string{ prefix }).string() + "-XXXXXX" };
  std::vector<char> buf(pattern.begin(), pattern.end());
  buf.push_back('\0');
  // mkdtemp creates with mode 0700 and fails if the name exists, so the claim is atomic.
  if (::mkdtemp(buf.data()) == nullptr) {
    throw_system_error(errno, std::generic_category(), { "mkdtemp failed" });
  }
  return std::filesystem::path{ buf.data() };
}

void touch_file(std::filesystem::path const &path, std::string_view content) {
  int const fd{ ::open(path.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644) };
  if (fd == -1) {
    throw_system_error(errno, std::system_category(), { "Failed to touch file: ", path });
  }
  if (!content.empty() && ::write(fd, content.data(), content.size()) !=
                              static_cast<ssize_t>(content.size())) {
    int const err{ errno };
    ::close(fd);
    ::unlink(path.c_str());  // the caller fails, and a marker is believed if it exists
    throw_system_error(err, std::system_category(), { "Failed to write file: ", path });
  }
  ::close(fd);
}

std::int64_t file_date(std::filesystem::path const &path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) {
    throw_system_error(errno, std::system_category(), { "Failed to stat: ", path });
  }
  return st.st_mtime;
}

namespace {

[[noreturn]] void throw_flush_error(int err, std::filesystem::path const &what) {
  throw_system_error(err, std::system_category(), { "Failed to flush: ", what });
}

// `flush`'s errno, or 0, once no signal cuts it short.
int flushed(function_ref<int()> flush) {
  for (;;) {
    int const rc{ flush() };
    int const err{ rc > 0 ? rc : rc ? errno : 0 };  // fsync_volume_np may return its errno
    if (err != EINTR) { return err; }
  }
}

// Whether errno `err` says this filesystem has no such flush, rather than that it failed.
bool unsupported(int err) {
  auto const errs = { EINVAL, ENOTSUP, EOPNOTSUPP, ENOSYS, ENOTTY };
  return std::ranges::find(errs, err) != errs.end();
}

void end_flush(int fd, int err, std::filesystem::path const &what) {
  ::close(fd);
  if (err && !unsupported(err)) { throw_flush_error(err, what); }
}

// Everything written to `dir`'s volume, by whomever.
void flush_volume(std::filesystem::path const &dir) {
  int const fd{ ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
  if (fd == -1) { throw_flush_error(errno, dir); }
  int const err{ flushed([&] {
#ifdef __APPLE__
    return ::fsync_volume_np(fd, SYNC_VOLUME_FULLSYNC | SYNC_VOLUME_WAIT);
#else
    return ::syncfs(fd);
#endif
  }) };
  end_flush(fd, err, dir);
}

}  // namespace

void flush_file(std::filesystem::path const &file, [[maybe_unused]] bool barrier) {
  constexpr int kFlags{ O_NOFOLLOW | O_CLOEXEC };
  int const readable{ ::open(file.c_str(), O_RDONLY | kFlags) };
  int const fd{ readable != -1 ? readable : ::open(file.c_str(), O_WRONLY | kFlags) };
  if (fd == -1) { throw_flush_error(errno, file); }
  int const err{ [&] {
#ifdef __APPLE__  // whose fsync leaves the drive to order what it was given
    for (int const how : { F_BARRIERFSYNC, F_FULLFSYNC }) {  // local volumes know both
      if (!barrier) { break; }
      if (int const e{ flushed([&] { return ::fcntl(fd, how); }) }; !unsupported(e)) {
        return e;
      }
    }
#endif
    return flushed([&] { return ::fsync(fd); });  // a network's: its server's word
  }() };
  end_flush(fd, err, file);
}

void flush_tree(std::filesystem::path const &dir, child_names skip) {
#ifdef __APPLE__
  constexpr auto kMost{ std::numeric_limits<std::size_t>::max() };
#else
  constexpr std::size_t kMost{ 64 };  // each fsync may be a journal commit of its own
#endif
  try {
    if (flush_files(dir, skip, kMost)) { return; }
  } catch (std::system_error const &e) {  // a mode, 0111 say, can keep even the owner out
    if (e.code() != std::errc::permission_denied) { throw; }
  }
  flush_volume(dir);  // the second choice: it waits for everyone's writes
}

bool file_exists(std::filesystem::path const &path) {
  // On Unix, directory caching isn't an issue - std::filesystem::exists is sufficient
  return std::filesystem::exists(path);
}

bool can_execute_file(std::filesystem::path const &path) {
  std::error_code ec;  // size before access(): a zero-length file passes X_OK
  return std::filesystem::is_regular_file(path, ec) &&
         std::filesystem::file_size(path, ec) > 0 && !ec &&
         ::access(path.c_str(), X_OK) == 0;
}

namespace {

dir_scan_string dir_join(dir_scan_string const &dir, char const *name) {
  dir_scan_string out;
  out.reserve(dir.size() + 1 + std::strlen(name));
  out.append(dir);
  if (!out.empty() && out.back() != '/') { out.push_back('/'); }
  out.append(name);
  return out;
}

bool is_dot(char const *name) {
  return name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]));
}

// An open directory stream and the descriptor it owns. opendir() is open() +
// fdopendir() with no window where the descriptor is orphaned, and dirfd()
// hands the descriptor back for fstatat(), so nothing outside needs to hold it.
class scoped_dir : unmovable {
 public:
  explicit scoped_dir(char const *path) : d_{ ::opendir(path) } {}
  ~scoped_dir() {
    if (d_) { ::closedir(d_); }
  }

  explicit operator bool() const { return d_ != nullptr; }

  int fd() const { return ::dirfd(d_); }
  dirent const *next() { return ::readdir(d_); }

 private:
  DIR *d_;
};

}  // namespace

dir_scan_string dir_scan_root(std::filesystem::path const &root) { return root.native(); }

void dir_scan_one(dir_scan_string const &dir, dir_size &acc, dir_scan_push push) {
  // Resolve the directory once, then stat children against its descriptor:
  // fstatat walks a single name instead of the whole path per file, which is
  // where a path-at-a-time walker burns most of its kernel time on deep trees.
  scoped_dir d{ dir.c_str() };
  if (!d) { return; }
  int const fd{ d.fd() };

  while (dirent const *const e{ d.next() }) {
    char const *const name{ e->d_name };
    if (is_dot(name)) { continue; }

    switch (e->d_type) {
      case DT_DIR:
        ++acc.dirs;
        push(dir_join(dir, name));
        continue;
      case DT_LNK: continue;  // a symlinked tree is billed to whoever owns it
      case DT_REG:
      case DT_UNKNOWN: break;  // need st_size, or the fs withheld the type
      default: continue;       // sockets, fifos, devices hold no payload
    }

    struct stat st;
    if (::fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) { continue; }
    if (S_ISDIR(st.st_mode)) {
      ++acc.dirs;
      push(dir_join(dir, name));
    } else if (S_ISREG(st.st_mode)) {
      acc.bytes += static_cast<std::uint64_t>(st.st_size);
      ++acc.files;
    }
  }
}

std::vector<dir_entry> dir_list(std::filesystem::path const &dir) {
  std::vector<dir_entry> out;

  scoped_dir d{ dir.c_str() };
  if (!d) { return out; }
  int const fd{ d.fd() };

  while (dirent const *const e{ d.next() }) {
    if (is_dot(e->d_name)) { continue; }

    dir_entry entry{ e->d_name, false, false };
    switch (e->d_type) {
      case DT_DIR: entry.is_dir = true; break;
      case DT_LNK: entry.is_symlink = true; break;
      case DT_REG: break;
      default: {
        struct stat st;
        if (!::fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW)) {
          entry.is_dir = S_ISDIR(st.st_mode);
          entry.is_symlink = S_ISLNK(st.st_mode);
        }
      } break;
    }
    out.push_back(std::move(entry));
  }

  return out;
}

bool file_released(std::filesystem::path const &) { return true; }

std::vector<file_holder> file_holders(std::filesystem::path const &) { return {}; }

void mark_not_indexed(std::filesystem::path const &) {}

std::string volume_key(std::filesystem::path const &dir) {
  // A directory that will not stat keys as itself: a narrower key, never a wrong one.
  struct stat st;
  return ::stat(dir.c_str(), &st)
             ? dir.string()
             : std::to_string(static_cast<unsigned long long>(st.st_dev));
}

std::string hard_link_key(std::filesystem::path const &path) {
  struct stat st;
  if (::stat(path.c_str(), &st) || st.st_nlink < 2) { return {}; }
  return std::to_string(static_cast<unsigned long long>(st.st_dev)) + ":" +
         std::to_string(static_cast<unsigned long long>(st.st_ino));
}

symlink_refusal symlink_probe(std::filesystem::path const &dir) {
  // No account lacks the right; a filesystem can. A private directory means no name of
  // anyone else's is touched.
  auto const probe{ create_unique_dir(dir, ".envy-symlink-probe") };
  auto const link{ probe / "link" };
  int const err{ ::symlink("target", link.c_str()) ? errno : 0 };
  if (!err) { ::unlink(link.c_str()); }
  ::rmdir(probe.c_str());
  // vfat says EPERM; macOS msdos and exfat, and SMB without unix extensions, ENOTSUP or
  // EOPNOTSUPP (one value on Linux, two on macOS).
  constexpr int kUnsupported[]{ EPERM, ENOSYS, ENOTSUP, EOPNOTSUPP };
  return std::ranges::find(kUnsupported, err) != std::ranges::end(kUnsupported)
             ? symlink_refusal::VOLUME
             : symlink_refusal::NONE;
}

void retype_symlinks(std::vector<std::filesystem::path> const &) {}

// SIGKILL, not abort(): both die without running destructors, but SIGABRT is a
// Mach exception, so macOS writes a crash report and pops a "quit unexpectedly"
// dialog for every deliberate kill the cache tests perform. A kernel kill is
// not reported, and abrupt kernel termination is what those tests simulate.
[[noreturn]] void terminate_process() {
  ::kill(::getpid(), SIGKILL);
  _exit(137);  // Unreachable: SIGKILL cannot be caught, blocked, or ignored.
}

bool is_tty() { return ::isatty(::fileno(stderr)) != 0; }

platform_id native() { return platform_id::POSIX; }

std::string_view os_name() {
#if defined(__APPLE__) && defined(__MACH__)
  return "darwin";
#elif defined(__linux__)
  return "linux";
#else
#error "unsupported POSIX OS"
#endif
}

std::string_view arch_name() {
#if defined(__aarch64__) || defined(__arm64__)
  return "arm64";
#elif defined(__x86_64__)
  return "x86_64";
#else
#error "unsupported architecture"
#endif
}

std::error_code remove_all_with_retry(std::filesystem::path const &target) {
  // On POSIX, file deletion works even with open handles (files get unlinked
  // but data persists until all handles close). No retry needed.
  std::error_code ec;
  std::filesystem::remove_all(target, ec);
  return ec;
}

bool remove_file(std::filesystem::path const &path) { return ::unlink(path.c_str()) == 0; }

bool remove_empty_dir(std::filesystem::path const &path) {
  return ::rmdir(path.c_str()) == 0;
}

bool clone_file(std::filesystem::path const &src, std::filesystem::path const &dst) {
#if defined(__APPLE__)
  // Carries the mode, the times and the xattrs with it, which a copy_file does not; none
  // of that is in the tree digest, so a cloned copy and a copied one compare equal.
  return ::clonefile(src.c_str(), dst.c_str(), 0) == 0;
#elif defined(__linux__)
  struct stat st{};
  if (::stat(src.c_str(), &st)) { return false; }

  int const in{ ::open(src.c_str(), O_RDONLY | O_CLOEXEC) };
  if (in < 0) { return false; }
  int const out{
    ::open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st.st_mode & 07777)
  };
  if (out < 0) {
    ::close(in);
    return false;
  }

  // FICLONE shares extents rather than copying them, and fails on a filesystem or a
  // cross-device pair that cannot: the empty file it would leave has to go. The mode
  // needs fchmod on top of open's argument, which the umask filters -- and the exec bit
  // is in the tree digest, so losing it would redeploy the package on every run.
  bool const cloned{ ::ioctl(out, FICLONE, in) == 0 &&
                     ::fchmod(out, st.st_mode & 07777) == 0 };
  ::close(out);
  ::close(in);
  if (!cloned) {
    std::error_code ec;
    std::filesystem::remove(dst, ec);
  }
  return cloned;
#else
  (void)src, (void)dst;
  return false;
#endif
}

int get_process_id() { return static_cast<int>(getpid()); }

std::vector<std::string> get_environment() {
  std::vector<std::string> result;
  for (char **ep = environ; *ep; ++ep) { result.emplace_back(*ep); }
  return result;
}

int exec_process(std::filesystem::path const &binary,
                 char **argv,
                 std::vector<std::string> env) {
  std::vector<char *> envp;
  envp.reserve(env.size() + 1);
  for (auto &e : env) { envp.push_back(e.data()); }
  envp.push_back(nullptr);

  restore_open_file_limit();
  execve(binary.c_str(), argv, envp.data());
  throw_runtime_error({ "exec_process: execve failed: ", std::strerror(errno) });
}

int run_process_quiet(std::filesystem::path const &binary,
                      char **argv,
                      std::vector<std::string> env) {
  std::vector<char *> envp;
  envp.reserve(env.size() + 1);
  for (auto &e : env) { envp.push_back(e.data()); }
  envp.push_back(nullptr);

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_adddup2(&actions, 1, 2);
  pid_t pid{};
  int const err{
    ::posix_spawn(&pid, binary.c_str(), &actions, nullptr, argv, envp.data())
  };
  posix_spawn_file_actions_destroy(&actions);
  if (err != 0) {
    throw_system_error(err, std::generic_category(), { "posix_spawn ", binary });
  }

  int status{};
  while (::waitpid(pid, &status, 0) == -1) {
    if (errno != EINTR) {
      throw_system_error(errno, std::generic_category(), { "waitpid ", binary });
    }
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

std::string_view exe_suffix() { return ""; }

std::filesystem::path exe_name(std::string_view base) {
  return std::filesystem::path{ std::string{ base } };
}

}  // namespace envy::platform
