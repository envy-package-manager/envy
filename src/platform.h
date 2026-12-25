#pragma once

#include "util.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// Platform-specific unreachable hint. Use compiler intrinsics where available
// while remaining safe for MSVC which lacks __builtin_unreachable.
#if defined(_MSC_VER)
#define ENVY_UNREACHABLE() __assume(0)
#else
#define ENVY_UNREACHABLE() __builtin_unreachable()
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <io.h>
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

namespace envy { enum class platform_id { POSIX, WINDOWS }; }  // namespace envy

namespace envy::platform {

class file_lock : uncopyable {
 public:
  // Called when another envy already holds the lock, so a caller can draw a row instead of
  // looking hung. False blocks for however long that takes; true asks again in a moment,
  // for one that may yet give up, by throwing.
  using contended_cb_t = std::function<bool()>;

  explicit file_lock(std::filesystem::path const &path, contended_cb_t on_contended = {});
  ~file_lock();
  file_lock(file_lock &&) noexcept;
  file_lock &operator=(file_lock &&) noexcept;

  // Never waits: empty (false) while another holder has it.
  static file_lock try_acquire(std::filesystem::path const &path);

  explicit operator bool() const;

 private:
  struct impl;
  file_lock() = default;
  // Held, or null when another holder has it and `wait` is false.
  static std::unique_ptr<impl> acquire(std::filesystem::path const &path,
                                       bool wait,
                                       contended_cb_t const &on_contended);
  std::unique_ptr<impl> impl_;
};

// Files or whole directories. On Windows any open file under `from` blocks a rename, so a
// scanner's brief hold on a fresh one is waited out.
void atomic_rename(std::filesystem::path const &from, std::filesystem::path const &to);
void touch_file(std::filesystem::path const &path, std::string_view content = {});

// When the file was last written, in seconds since 1970.
std::int64_t file_date(std::filesystem::path const &path);
std::filesystem::path create_unique_temp_file(std::string_view prefix);

// Atomically claim a new private directory under `parent`, named `prefix`-<unique>.
// Owner-only on POSIX. A predictable name would let another user in a shared sticky /tmp
// pre-create the path and see (or influence) whatever is staged into it.
std::filesystem::path create_unique_dir(std::filesystem::path const &parent,
                                        std::string_view prefix);
// create_unique_dir under the system temp dir.
std::filesystem::path create_unique_temp_dir(std::string_view prefix);

// A rename made after this outlives a power loss only if every byte and name under `dir`
// does, but for what is in its children named in `skip`.
using child_names = std::initializer_list<std::string_view>;
void flush_tree(std::filesystem::path const &dir, child_names skip);
// flush_tree a file at a time: each goes to the disk, then one barrier orders them all.
// False, having done nothing, for more than `most` files. Throws for one that won't open.
bool flush_files(std::filesystem::path const &dir, child_names skip, std::size_t most);
void flush_file(std::filesystem::path const &file, bool barrier);
bool file_exists(std::filesystem::path const &path);

// Regular, non-empty, and executable where that is a concept. `exists` accepts a directory
// and a zero-length file, both of which fail at exec instead of falling through.
bool can_execute_file(std::filesystem::path const &path);

// One immediate child of a directory, as reported by the platform's native
// enumeration (POSIX d_type, Windows file attributes).
struct dir_entry {
  std::string name;
  bool is_dir{ false };
  bool is_symlink{ false };  // reparse point on Windows; never traversed
};

// Aggregate of one directory tree. Bytes are apparent file sizes. A symlink
// *encountered during the walk* is counted as neither file nor directory and
// its target is not descended into, so no tree is measured twice however it is
// linked. A root named by the caller is opened as named — like every other path
// here, and unlike its children, since refusing to open it would break a cache
// root that lives behind a symlink or a junction.
struct dir_size {
  std::uint64_t bytes{ 0 };
  std::uint64_t files{ 0 };
  std::uint64_t dirs{ 0 };
};

// Immediate children of `dir`, in filesystem order; empty if unreadable.
std::vector<dir_entry> dir_list(std::filesystem::path const &dir);

// Running totals across every root, reported from a worker thread at most ~20x a second.
// No end total until the walk finishes, so a caller draws a spinner, never a bar.
using dir_scan_progress = function_ref<void(dir_size const &running)>;

// Measure every root concurrently; results are index-aligned with `roots`.
// Missing or unreadable roots yield zeroes. `threads == 0` uses hardware
// concurrency. Traversal is native (openat/fdopendir/fstatat, FindFirstFileExW
// with FIND_FIRST_EX_LARGE_FETCH) rather than std::filesystem, which
// re-resolves a full path per entry and cannot be driven from many threads
// without re-walking shared prefixes.
std::vector<dir_size> dir_sizes(std::vector<std::filesystem::path> const &roots,
                                unsigned threads = 0,
                                dir_scan_progress progress = {});

// Native path string: UTF-16 on Windows, bytes elsewhere. Traversal stays in
// the OS encoding; conversion happens only at the public boundary.
using dir_scan_string = std::filesystem::path::string_type;
using dir_scan_push = function_ref<void(dir_scan_string)>;

// Per-platform traversal hooks driving dir_sizes(); not called directly.
// dir_scan_root() adapts a path for native traversal; dir_scan_one() folds one
// directory's files into `acc` and hands each child directory to `push`.
dir_scan_string dir_scan_root(std::filesystem::path const &root);
void dir_scan_one(dir_scan_string const &dir, dir_size &acc, dir_scan_push push);

std::optional<std::filesystem::path> get_default_cache_root();
char const *get_default_cache_root_env_vars();

std::filesystem::path get_exe_path();

void env_var_set(char const *name, char const *value);
void env_var_unset(char const *name);

// Remove directory recursively with retry logic for Windows file locking issues.
// On Windows, antivirus/indexer may hold file handles briefly after creation.
// Returns default error_code on success, or the final OS error on failure.
std::error_code remove_all_with_retry(std::filesystem::path const &target);

// One unlink, one rmdir, native and without std::filesystem's per-call
// status() and error_code construction: a bulk tree operation makes these calls once per
// entry, where that overhead is the measurement. False means it did not happen -- the
// caller decides whether that is fatal.
bool remove_file(std::filesystem::path const &path);
bool remove_empty_dir(std::filesystem::path const &path);

// Copy `src` to `dst` by sharing its blocks copy-on-write, preserving the mode: APFS
// `clonefile`, btrfs/XFS `FICLONE`. False -- not an error -- when the platform, the
// filesystem or the pair of volumes has no such thing, which is every caller's cue to
// copy the bytes instead. `dst` must not exist; on false nothing is left behind.
bool clone_file(std::filesystem::path const &src, std::filesystem::path const &dst);

// False while another handle on `path` could fail a reader, a launch, a rename, or a
// delete. Such a handle has write or delete access, or shares less than read and delete
// (an antivirus scan, an indexer). Other probe errors return true and are left for the
// consumer to report. Share modes exist only on Windows, so POSIX returns true.
bool file_released(std::filesystem::path const &path);

// One string for every name of a hard-linked file on this host. Empty when `path` is its
// only name or the filesystem will not say.
std::string hard_link_key(std::filesystem::path const &path);

struct file_holder {
  std::uint32_t pid;
  std::string name;  // image file name, UTF-8
};

// Processes with `path` open, from Restart Manager. Best effort. Empty when the query
// fails, and always empty on POSIX.
std::vector<file_holder> file_holders(std::filesystem::path const &path);

// Mark a directory as not interesting to the Windows Search Indexer
// (FILE_ATTRIBUTE_NOT_CONTENT_INDEXED).  Children inherit the attribute.
// POSIX: no-op.
void mark_not_indexed(std::filesystem::path const &dir);

// A payload holds a symlink this process cannot create. envy never writes a stub or drops
// the entry in its place -- the tree would differ by machine -- and no fallback does
// better on the same host, so a depot import rethrows this rather than fetching.
class symlink_unavailable : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Why this process cannot create a symbolic link where it is about to write one.
enum class symlink_refusal : std::uint8_t {
  NONE,     // it can
  ACCOUNT,  // a Windows account neither elevated nor under Developer Mode
  VOLUME,   // a filesystem without links: FAT, exFAT, some network shares
};

// Whether links can be made in `dir`, an existing directory. Probed once per volume, with
// a dangling link in a private directory made under `dir` and removed; throws if no such
// directory can be made, and any link failure but those refusals answers NONE, leaving
// the real creation to report.
// ENVY_TEST_NO_SYMLINKS answers ACCOUNT on every platform, or VOLUME when set to
// "volume", so tests reach either refusal on any host.
symlink_refusal symlinks_refused(std::filesystem::path const &dir);

// Throws symlink_unavailable naming `package` (empty: none), the link `entry`, why it
// cannot be made in `dir`, and how to fix that.
[[noreturn]] void throw_symlink_unavailable(std::string_view package,
                                            std::string_view entry,
                                            symlink_refusal why,
                                            std::filesystem::path const &dir);

// symlinks_refused()'s per-OS hooks; not called directly. volume_key names the volume
// holding `dir`; symlink_probe tries a link there.
std::string volume_key(std::filesystem::path const &dir);
symlink_refusal symlink_probe(std::filesystem::path const &dir);

// Windows types a link as a file or a directory and opens it only as that, yet libarchive
// types one by its target's text and libgit2 calls a missing target a directory. Each of
// `links` whose type disagrees with what its target resolves to is made again, keeping
// its target; a dangling link is a file link, as Git for Windows makes it. Call once the
// whole tree is written: a link may target a later one. Throws if a link cannot be made
// again. POSIX links have no type: a no-op.
void retype_symlinks(std::vector<std::filesystem::path> const &links);

[[noreturn]] void terminate_process();

bool is_tty();

platform_id native();
std::string_view os_name();
std::string_view arch_name();
inline platform_target host() { return { os_name(), arch_name() }; }

// Platform-correct executable suffix: ".exe" on Windows, "" otherwise.
std::string_view exe_suffix();
// Platform-correct executable filename: base + exe_suffix().
std::filesystem::path exe_name(std::string_view base);

// Read the current process environment as a list of "KEY=VALUE" strings.
std::vector<std::string> get_environment();

int get_process_id();

// Lift the open-file limit towards the host's (macOS starts a process at 256); put the
// caller's back right before an exec (allocates nothing: safe after fork). POSIX only.
void raise_open_file_limit();
void restore_open_file_limit() noexcept;

// Closes every descriptor from `first` up. Allocates nothing: safe after fork. POSIX only.
void close_fds_from(int first) noexcept;

// Execute a child process with explicit environment.
int exec_process(std::filesystem::path const &binary,
                 char **argv,
                 std::vector<std::string> env);

// Run a child with this env and every stdio stream on the null device; its exit code (-1
// if a signal ended it). Throws if it cannot start.
int run_process_quiet(std::filesystem::path const &binary,
                      char **argv,
                      std::vector<std::string> env);

}  // namespace envy::platform
