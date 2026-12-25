#include "platform.h"
#include "util.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <restartmanager.h>
#include <winternl.h>

// ntdll's; the SDK declares it only for drivers.
extern "C" NTSTATUS NTAPI NtFlushBuffersFileEx(HANDLE file,
                                               ULONG flags,
                                               PVOID parameters,
                                               ULONG parameters_size,
                                               PIO_STATUS_BLOCK io);

namespace envy::platform {
namespace {

// Antivirus and the indexer hold fresh files for a moment, so what they block is tried
// again: after 50, 100, ... 1000 ms, ~3.5 s in all. Returns the last try's error.
DWORD retry_while_held(function_ref<DWORD()> attempt) {
  constexpr int kMaxTries{ 8 };
  for (int tries{ 1 };; ++tries) {
    DWORD const err{ attempt() };
    bool const held{ err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION ||
                     err == ERROR_ACCESS_DENIED };
    if (!held || tries == kMaxTries) { return err; }
    DWORD const delay_ms{ DWORD{ 25 } << tries };
    ::Sleep(delay_ms < 1000 ? delay_ms : 1000);
  }
}

}  // namespace

struct file_lock::impl {
  HANDLE handle;
  std::filesystem::path lock_path;
};

file_lock::~file_lock() {
  if (impl_) {
    OVERLAPPED ovlp{};
    ::UnlockFileEx(impl_->handle, 0, MAXDWORD, MAXDWORD, &ovlp);
    ::CloseHandle(impl_->handle);

    // Delete lock file after closing handle
    std::error_code ec;
    std::filesystem::remove(impl_->lock_path, ec);
    // Ignore errors - file may be held by another process, which is expected
  }
}

file_lock::file_lock(file_lock &&) noexcept = default;
file_lock &file_lock::operator=(file_lock &&) noexcept = default;

file_lock::operator bool() const { return impl_ != nullptr; }

// LOCALAPPDATA alone, absolute or unset, as envy.bat reads it. USERPROFILE\AppData\Local
// is only that folder's default; a relocated one would have meant a second cache (#448).
std::optional<std::filesystem::path> get_default_cache_root() {
  char const *v{ std::getenv("LOCALAPPDATA") };
  if (std::filesystem::path p{ v ? v : "" }; p.is_absolute()) { return p / "envy"; }
  return std::nullopt;
}

char const *get_default_cache_root_env_vars() { return "LOCALAPPDATA"; }

std::filesystem::path get_exe_path() {
  std::vector<wchar_t> buf(32768);
  if (::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size())) == 0) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "GetModuleFileNameW failed" });
  }
  return std::filesystem::path{ buf.data() };
}

namespace {

// UTF-8, as shell_getenv reads the environment.
std::wstring env_wide(char const *s) {
  int const n{ ::MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0) };
  std::wstring out(n > 0 ? static_cast<size_t>(n) : 1, L'\0');
  if (n > 0) { ::MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), n); }
  out.resize(out.size() - 1);  // the terminator
  return out;
}

}  // namespace

// _wputenv_s writes the CRT's copy and the OS block both, so getenv and children agree.
// An empty value removes the name: the CRT cannot hold one. A value of 32767 UTF-16 units
// or more fast-fails the process inside the CRT, so it throws here instead.
void env_var_set(char const *name, char const *value) {
  if (name == nullptr || value == nullptr) {
    throw std::invalid_argument("env_var_set: null name or value");
  }
  constexpr size_t kValueMax{ 32766 };
  std::wstring const wide{ env_wide(value) };
  if (wide.size() > kValueMax) {
    throw_runtime_error({ "env_var_set: ",
                          name,
                          " is ",
                          std::to_string(wide.size()),
                          " UTF-16 units long; Windows holds at most ",
                          std::to_string(kValueMax) });
  }
  if (::_wputenv_s(env_wide(name).c_str(), wide.c_str()) != 0) {
    throw_runtime_error({ "env_var_set: failed to set ", name });
  }
}

void env_var_unset(char const *name) {
  if (name == nullptr) { throw std::invalid_argument("env_var_unset: null name"); }
  if (::_wputenv_s(env_wide(name).c_str(), L"") != 0) {
    throw_runtime_error({ "env_var_unset: failed to unset ", name });
  }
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
  // A holder deletes the file just after closing it, and an open landing on that deletion
  // is refused. Over in a moment, so ask again for a second before calling it a failure.
  HANDLE const h{ [&] {
    for (int tries{ 100 };; ::Sleep(10)) {
      HANDLE const opened{ ::CreateFileW(path.c_str(),
                                         GENERIC_READ | GENERIC_WRITE,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         nullptr,
                                         OPEN_ALWAYS,
                                         FILE_ATTRIBUTE_NORMAL,
                                         nullptr) };
      if (opened != INVALID_HANDLE_VALUE || --tries == 0) { return opened; }
      if (DWORD const err{ ::GetLastError() }; err != ERROR_SHARING_VIOLATION &&
                                               err != ERROR_ACCESS_DENIED &&
                                               err != ERROR_DELETE_PENDING) {
        return opened;
      }
    }
  }() };
  if (h == INVALID_HANDLE_VALUE) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "Failed to open lock file: ", path });
  }

  // Probe first: a refusal means someone else holds the entry, so the wait below is
  // open-ended — the only kind worth announcing.
  OVERLAPPED probe{};
  if (!::LockFileEx(h,
                    LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                    0,
                    MAXDWORD,
                    MAXDWORD,
                    &probe)) {
    // A held lock is contention; a bad handle is not, and the call below reports it.
    bool const held{ ::GetLastError() == ERROR_LOCK_VIOLATION };
    if (held && !wait) {
      ::CloseHandle(h);
      return nullptr;
    }
    bool taken{ false };
    try {
      while (held && !taken && on_contended && on_contended()) {
        ::Sleep(100);
        OVERLAPPED again{};
        taken = ::LockFileEx(h,
                             LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                             0,
                             MAXDWORD,
                             MAXDWORD,
                             &again);
      }
    } catch (...) {
      ::CloseHandle(h);
      throw;
    }

    OVERLAPPED ovlp{};
    if (!taken &&
        !::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &ovlp)) {
      DWORD const err{ ::GetLastError() };
      ::CloseHandle(h);
      throw_system_error(err,
                         std::system_category(),
                         { "Failed to acquire file lock: ", path });
    }
  }

  return std::make_unique<impl>(impl{ .handle = h, .lock_path = path });
}

void atomic_rename(std::filesystem::path const &from, std::filesystem::path const &to) {
  if (DWORD const err{ retry_while_held([&]() -> DWORD {
        return ::MoveFileExW(from.c_str(),
                             to.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
                   ? DWORD{ ERROR_SUCCESS }
                   : ::GetLastError();
      }) }) {
    throw_system_error(err,
                       std::system_category(),
                       { "Failed to rename ", from, " to ", to });
  }
}

std::filesystem::path create_unique_temp_file(std::string_view prefix) {
  static std::atomic<uint64_t> counter{ 0 };
  auto const seq{ counter.fetch_add(1, std::memory_order_seq_cst) };
  DWORD const pid{ ::GetCurrentProcessId() };
  auto name{ std::string{ prefix } + "-" + std::to_string(pid) + "-" +
             std::to_string(seq) };
  auto p{ std::filesystem::temp_directory_path() / name };

  HANDLE const h{ ::CreateFileW(p.c_str(),
                                GENERIC_WRITE,
                                0,
                                nullptr,
                                CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL,
                                nullptr) };
  if (h == INVALID_HANDLE_VALUE) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "Failed to create temp file: ", p });
  }
  ::CloseHandle(h);
  return p;
}

std::string volume_key(std::filesystem::path const &dir) {
  // A directory whose volume will not say keys as itself: narrower, never wrong.
  std::wstring root(MAX_PATH + 1, L'\0');
  return ::GetVolumePathNameW(dir_scan_root(std::filesystem::absolute(dir)).c_str(),
                              root.data(),
                              static_cast<DWORD>(root.size()))
             ? std::filesystem::path{ root.c_str() }.string()
             : dir.string();
}

std::string hard_link_key(std::filesystem::path const &path) {
  HANDLE const h{ ::CreateFileW(path.c_str(),
                                FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr,
                                OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL,
                                nullptr) };
  if (h == INVALID_HANDLE_VALUE) { return {}; }
  FILE_STANDARD_INFO links{};
  FILE_ID_INFO id{};  // 128 bits: ReFS repeats the 64-bit file index
  bool const linked{
    ::GetFileInformationByHandleEx(h, FileStandardInfo, &links, sizeof(links)) &&
    links.NumberOfLinks > 1 &&
    ::GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof(id))
  };
  ::CloseHandle(h);
  return linked ? std::string{ reinterpret_cast<char const *>(&id), sizeof(id) }
                : std::string{};
}

symlink_refusal symlink_probe(std::filesystem::path const &dir) {
  // A dangling link needs the same right as any other and no target; a private directory
  // means no name of anyone else's is touched. The flag is the one libarchive and libgit2
  // pass: under Developer Mode it is the whole right.
  auto const probe{ create_unique_dir(dir, ".envy-symlink-probe") };
  auto const link{ dir_scan_root(std::filesystem::absolute(probe / "link")) };
  DWORD const err{ ::CreateSymbolicLinkW(link.c_str(),
                                         L"target",
                                         SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)
                       ? DWORD{ ERROR_SUCCESS }
                       : ::GetLastError() };
  if (err == ERROR_SUCCESS) { ::DeleteFileW(link.c_str()); }
  ::RemoveDirectoryW(dir_scan_root(std::filesystem::absolute(probe)).c_str());
  switch (err) {
    case ERROR_PRIVILEGE_NOT_HELD: return symlink_refusal::ACCOUNT;
    case ERROR_INVALID_FUNCTION:  // FAT and exFAT: no reparse points at all
    case ERROR_NOT_SUPPORTED: return symlink_refusal::VOLUME;
    default: return symlink_refusal::NONE;
  }
}

void retype_symlinks(std::vector<std::filesystem::path> const &links) {
  namespace fs = std::filesystem;
  // A link resolving through a mistyped one cannot answer until that one is fixed, so
  // passes repeat until one changes nothing; a pass per link bounds the longest chain.
  for (std::size_t pass{ 0 }; pass <= links.size(); ++pass) {
    bool changed{ false };
    for (auto const &link : links) {
      auto const native{ dir_scan_root(fs::absolute(link)) };  // \\?\: trees nest deep
      std::error_code ec;
      if (fs::symlink_status(native, ec).type() != fs::file_type::symlink) {
        continue;  // gone, replaced, or a junction: no file-or-directory flag to fix
      }
      auto const target{ fs::read_symlink(native, ec) };
      DWORD const attrs{ ::GetFileAttributesW(native.c_str()) };  // the link's own
      if (ec || attrs == INVALID_FILE_ATTRIBUTES) { continue; }
      bool const is_dir{ (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 };
      // The target, never the link: a mistyped link will not open, whichever way it errs.
      bool const want_dir{
        fs::is_directory(dir_scan_root(fs::absolute(link.parent_path() / target)), ec)
      };
      if (is_dir == want_dir) { continue; }
      if (!(is_dir ? ::RemoveDirectoryW(native.c_str()) : ::DeleteFileW(native.c_str())) ||
          !::CreateSymbolicLinkW(native.c_str(),
                                 target.c_str(),
                                 (want_dir ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0) |
                                     SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        throw_system_error(::GetLastError(),
                           std::system_category(),
                           { "cannot retype symbolic link ", link });
      }
      changed = true;
    }
    if (!changed) { return; }
  }
}

std::filesystem::path create_unique_dir(std::filesystem::path const &parent,
                                        std::string_view prefix) {
  static std::atomic<uint64_t> counter{ 0 };
  DWORD const pid{ ::GetCurrentProcessId() };

  // CreateDirectoryW fails with ERROR_ALREADY_EXISTS rather than reusing an existing
  // directory, so whoever wins the create owns the name. Retry on collision: the counter
  // is per-process, so a concurrent process could pick the same seq.
  for (int attempt{ 0 }; attempt < 16; ++attempt) {
    auto const seq{ counter.fetch_add(1, std::memory_order_seq_cst) };
    auto name{ std::string{ prefix } + "-" + std::to_string(pid) + "-" +
               std::to_string(seq) };
    auto p{ parent / name };
    if (::CreateDirectoryW(dir_scan_root(std::filesystem::absolute(p)).c_str(), nullptr)) {
      return p;
    }
    if (DWORD const err{ ::GetLastError() }; err != ERROR_ALREADY_EXISTS) {
      throw_system_error(err,
                         std::system_category(),
                         { "Failed to create temp directory: ", p });
    }
  }
  throw_runtime_error({ "Failed to create a unique temp directory under ", parent });
}

void touch_file(std::filesystem::path const &path, std::string_view content) {
  HANDLE const h{ ::CreateFileW(path.c_str(),
                                GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr,
                                CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                                nullptr) };

  if (h == INVALID_HANDLE_VALUE) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "Failed to touch file: ", path });
  }

  // Flush file buffers to ensure file metadata is committed to disk
  // before other processes try to read it. Critical for multi-process
  // cache synchronization on Windows.
  if (DWORD written{ 0 };
      (!content.empty() && !::WriteFile(h,
                                        content.data(),
                                        static_cast<DWORD>(content.size()),
                                        &written,
                                        nullptr)) ||
      !::FlushFileBuffers(h)) {
    DWORD const err{ ::GetLastError() };
    ::CloseHandle(h);
    ::DeleteFileW(
        path.c_str());  // the caller fails, and a marker is believed if it exists
    throw_system_error(err,
                       std::system_category(),
                       { "Failed to flush file buffers: ", path });
  }

  ::CloseHandle(h);
}

std::int64_t file_date(std::filesystem::path const &path) {
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
    throw_system_error(::GetLastError(),
                       std::system_category(),
                       { "Failed to stat: ", path });
  }
  auto const ticks{ static_cast<std::int64_t>(data.ftLastWriteTime.dwHighDateTime) << 32 |
                    data.ftLastWriteTime.dwLowDateTime };
  return ticks / 10'000'000 - 11'644'473'600;  // from 100 ns ticks since 1601
}

void flush_file(std::filesystem::path const &file, bool barrier) {
  auto const flush{ [&]() -> DWORD {
    // A flush needs write access, which a read-only file gives no one.
    DWORD const attrs{ ::GetFileAttributesW(file.c_str()) };
    bool const locked{ attrs != INVALID_FILE_ATTRIBUTES &&
                       (attrs & FILE_ATTRIBUTE_READONLY) };
    if (locked) {
      ::SetFileAttributesW(file.c_str(), attrs & ~DWORD{ FILE_ATTRIBUTE_READONLY });
    }
    HANDLE const h{ ::CreateFileW(file.c_str(),
                                  GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr,
                                  OPEN_EXISTING,
                                  FILE_FLAG_OPEN_REPARSE_POINT,
                                  nullptr) };
    DWORD const opened{ h == INVALID_HANDLE_VALUE ? ::GetLastError()
                                                  : DWORD{ ERROR_SUCCESS } };
    if (locked) { ::SetFileAttributesW(file.c_str(), attrs); }
    if (opened != ERROR_SUCCESS) { return opened; }

    // Only the data: the metadata is in NTFS's log, in order, and the barrier's
    // FlushFileBuffers writes that and empties the disk's own cache, once for all files.
    constexpr ULONG kDataOnly{ 0x1 };  // FLUSH_FLAGS_FILE_DATA_ONLY, which NTFS knows
    IO_STATUS_BLOCK io{};
    bool const flushed{ (!barrier &&
                         ::NtFlushBuffersFileEx(h, kDataOnly, nullptr, 0, &io) >= 0) ||
                        ::FlushFileBuffers(h) };
    DWORD const err{ flushed ? DWORD{ ERROR_SUCCESS } : ::GetLastError() };
    ::CloseHandle(h);
    return err;
  } };
  if (DWORD const err{ retry_while_held(flush) }; err != ERROR_SUCCESS) {
    throw_system_error(err, std::system_category(), { "Failed to flush: ", file });
  }
}

void flush_tree(std::filesystem::path const &dir, child_names skip) {
  flush_files(dir, skip, std::numeric_limits<std::size_t>::max());
}

bool file_exists(std::filesystem::path const &path) {
  // On Windows, std::filesystem::exists() uses cached directory listings that aren't
  // invalidated by FlushFileBuffers. To bypass the cache, we directly attempt to open
  // the file - this forces Windows to check the actual filesystem.
  HANDLE const h{ ::CreateFileW(path.c_str(),
                                GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr,
                                OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL,
                                nullptr) };

  if (h != INVALID_HANDLE_VALUE) {
    ::CloseHandle(h);
    return true;
  }

  return false;
}

bool can_execute_file(std::filesystem::path const &path) {
  // No execute bit on Windows: regular and non-empty is as far as a check can go.
  std::error_code ec;
  return std::filesystem::is_regular_file(path, ec) &&
         std::filesystem::file_size(path, ec) > 0 && !ec;
}

namespace {

constexpr wchar_t kLongPrefix[]{ LR"(\\?\)" };
constexpr wchar_t kLongPrefixUnc[]{ LR"(\\?\UNC\)" };

dir_scan_string dir_join(dir_scan_string const &dir, wchar_t const *name) {
  dir_scan_string out{ dir };
  if (!out.empty() && out.back() != L'\\') { out.push_back(L'\\'); }
  out.append(name);
  return out;
}

bool is_dot(wchar_t const *name) {
  return name[0] == L'.' && (!name[1] || (name[1] == L'.' && !name[2]));
}

// FindExInfoBasic drops the 8.3 short-name lookup and LARGE_FETCH batches
// entries per syscall; sizes ride along with the enumeration, so measuring a
// tree costs no per-file opens at all.
HANDLE find_first(dir_scan_string const &pattern, WIN32_FIND_DATAW &fd) {
  return ::FindFirstFileExW(pattern.c_str(),
                            FindExInfoBasic,
                            &fd,
                            FindExSearchNameMatch,
                            nullptr,
                            FIND_FIRST_EX_LARGE_FETCH);
}

}  // namespace

dir_scan_string dir_scan_root(std::filesystem::path const &root) {
  // Cache trees nest deeply, so opt out of MAX_PATH once at the root and let
  // every child inherit the prefix. It demands a fully-qualified, backslash-only
  // path; the prefixed form is internal and never shown to the user.
  auto out{ root.lexically_normal().native() };
  for (auto &c : out) {
    if (c == L'/') { c = L'\\'; }
  }
  if (out.rfind(kLongPrefix, 0) == 0) { return out; }
  if (out.rfind(LR"(\\)", 0) == 0) { return kLongPrefixUnc + out.substr(2); }
  if (out.size() >= 2 && out[1] == L':') { return kLongPrefix + out; }
  return out;  // relative: leave alone, MAX_PATH applies
}

void dir_scan_one(dir_scan_string const &dir, dir_size &acc, dir_scan_push push) {
  WIN32_FIND_DATAW fd;
  HANDLE const h{ find_first(dir_join(dir, L"*"), fd) };
  if (h == INVALID_HANDLE_VALUE) { return; }

  do {
    if (is_dot(fd.cFileName)) { continue; }
    // A reparse point is billed to whoever owns its target.
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { continue; }

    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      ++acc.dirs;
      push(dir_join(dir, fd.cFileName));
    } else {
      acc.bytes += (static_cast<std::uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
      ++acc.files;
    }
  } while (::FindNextFileW(h, &fd));

  ::FindClose(h);
}

std::vector<dir_entry> dir_list(std::filesystem::path const &dir) {
  std::vector<dir_entry> out;

  WIN32_FIND_DATAW fd;
  HANDLE const h{ find_first(dir_join(dir_scan_root(dir), L"*"), fd) };
  if (h == INVALID_HANDLE_VALUE) { return out; }

  do {
    if (is_dot(fd.cFileName)) { continue; }
    out.push_back({ std::filesystem::path{ fd.cFileName }.string(),
                    (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
                    (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 });
  } while (::FindNextFileW(h, &fd));

  ::FindClose(h);
  return out;
}

[[noreturn]] void terminate_process() { ::TerminateProcess(::GetCurrentProcess(), 1); }

bool is_tty() { return ::_isatty(::_fileno(stderr)) != 0; }

platform_id native() { return platform_id::WINDOWS; }

std::string_view os_name() { return "windows"; }

std::string_view arch_name() {
#if defined(_M_ARM64)
  return "arm64";
#elif defined(_M_X64)
  return "x86_64";
#else
#error "unsupported architecture"
#endif
}

std::error_code remove_all_with_retry(std::filesystem::path const &target) {
  std::error_code ec;
  retry_while_held([&]() -> DWORD {
    std::filesystem::remove_all(target, ec);
    return static_cast<DWORD>(ec.value());
  });

  // remove_all is progressive — each retry removes more entries.  The last
  // call may error on the directory itself (Defender holding a dir handle)
  // yet the target is effectively gone by the time we check.  Also handles
  // the race where the handle is released between remove_all returning and
  // our probe.
  if (ec) {
    std::error_code probe_ec;
    bool const exists{ std::filesystem::exists(target, probe_ec) };
    if (!probe_ec && !exists) { return {}; }

    // Target still exists but might be an empty dir whose children were all
    // removed.  One non-recursive remove is cheap and handles that case.
    if (!probe_ec && exists) {
      std::filesystem::remove(target, probe_ec);
      if (!probe_ec) { return {}; }
    }
  }

  return ec;
}

bool file_released(std::filesystem::path const &path) {
  // Share checks consider data access and delete access only. Requesting read data and
  // delete fails against a handle that shares less than both. Sharing only read fails
  // against a handle with write or delete access. Together these catch the holders that
  // break 7-Zip (opens for read, sharing read), CreateProcess (fails against writers),
  // and a rename or delete. A reader that shares everything passes. The probe only opens
  // the file, and that open can still wait for an antivirus scan to finish.
  auto const probe{ [&](DWORD access) -> DWORD {
    HANDLE const h{ ::CreateFileW(path.c_str(),
                                  access,
                                  FILE_SHARE_READ,
                                  nullptr,
                                  OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL,
                                  nullptr) };
    if (h == INVALID_HANDLE_VALUE) { return ::GetLastError(); }
    ::CloseHandle(h);
    return ERROR_SUCCESS;
  } };
  DWORD err{ probe(FILE_READ_DATA | DELETE | FILE_READ_ATTRIBUTES) };
  // When delete access is denied (a read-only file, an ACL), probe for writers and for
  // readers that deny sharing. A directory fails both opens and counts as released.
  if (err == ERROR_ACCESS_DENIED) { err = probe(FILE_READ_DATA | FILE_READ_ATTRIBUTES); }
  return err != ERROR_SHARING_VIOLATION;
}

std::vector<file_holder> file_holders(std::filesystem::path const &path) {
  // Queries run one at a time. Restart Manager allows a limited number of sessions per
  // user session, shared with every other process, and this query is only a diagnostic.
  static std::mutex query_mutex;
  std::lock_guard const query_lock{ query_mutex };

  DWORD session{ 0 };
  WCHAR key[CCH_RM_SESSION_KEY + 1]{};
  if (::RmStartSession(&session, 0, key) != ERROR_SUCCESS) { return {}; }

  std::vector<RM_PROCESS_INFO> infos;
  LPCWSTR files[]{ path.c_str() };
  if (::RmRegisterResources(session, 1, files, 0, nullptr, 0, nullptr) == ERROR_SUCCESS) {
    UINT needed{ 0 };
    DWORD reasons{ 0 };
    DWORD rc{ ERROR_MORE_DATA };
    for (int tries{ 0 }; rc == ERROR_MORE_DATA && tries < 4; ++tries) {  // list may grow
      UINT count{ static_cast<UINT>(infos.size()) };
      rc = ::RmGetList(session, &needed, &count, infos.data(), &reasons);
      infos.resize(rc == ERROR_SUCCESS ? count : needed);
    }
    if (rc != ERROR_SUCCESS) { infos.clear(); }
  }
  ::RmEndSession(session);

  std::vector<file_holder> holders;
  std::vector<WCHAR> image(32768);  // the longest path Windows accepts
  for (auto const &info : infos) {
    DWORD const pid{ info.Process.dwProcessId };
    // Prefer the image name to Restart Manager's display name ("Antimalware Service
    // Executable"). The display name stays when OpenProcess is denied.
    std::wstring name{ info.strAppName };
    if (HANDLE const proc{
            ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) }) {
      DWORD len{ static_cast<DWORD>(image.size()) };
      if (::QueryFullProcessImageNameW(proc, 0, image.data(), &len)) {
        std::wstring_view const full{ image.data(), len };
        name = full.substr(full.find_last_of(L'\\') + 1);  // npos + 1 is 0, so all of it
      }
      ::CloseHandle(proc);
    }
    auto const utf8{ std::filesystem::path{ name }.u8string() };
    holders.push_back({ .pid = pid,
                        .name = std::string{ reinterpret_cast<char const *>(utf8.data()),
                                             utf8.size() } });
  }
  return holders;
}

void mark_not_indexed(std::filesystem::path const &dir) {
  DWORD const attrs{ ::GetFileAttributesW(dir.c_str()) };
  if (attrs == INVALID_FILE_ATTRIBUTES) { return; }
  if (attrs & FILE_ATTRIBUTE_NOT_CONTENT_INDEXED) { return; }
  ::SetFileAttributesW(dir.c_str(), attrs | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED);
}

bool remove_file(std::filesystem::path const &path) {
  if (::DeleteFileW(path.c_str())) { return true; }
  // A read-only file refuses to be deleted until the attribute goes, which is what the
  // STL's remove() does too. Anything else -- a handle an antivirus still holds -- is
  // the caller's cue to fall back to the retrying path.
  if (::GetLastError() != ERROR_ACCESS_DENIED) { return false; }
  DWORD const attrs{ ::GetFileAttributesW(path.c_str()) };
  if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_READONLY)) {
    return false;
  }
  ::SetFileAttributesW(path.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
  return ::DeleteFileW(path.c_str()) != 0;
}

bool remove_empty_dir(std::filesystem::path const &path) {
  return ::RemoveDirectoryW(path.c_str()) != 0;
}

bool clone_file(std::filesystem::path const &, std::filesystem::path const &) {
  // NTFS has no reflink. ReFS does (FSCTL_DUPLICATE_EXTENTS_TO_FILE), but it is not what
  // a developer machine formats with, and the caller's fallback is the ordinary copy.
  return false;
}

int get_process_id() { return static_cast<int>(GetCurrentProcessId()); }

void raise_open_file_limit() {}  // handles have no such limit
void restore_open_file_limit() noexcept {}

std::vector<std::string> get_environment() {
  std::vector<std::string> result;
  if (char *block{ GetEnvironmentStringsA() }; block) {
    for (char const *p = block; *p; p += std::strlen(p) + 1) { result.emplace_back(p); }
    FreeEnvironmentStringsA(block);
  }
  return result;
}

namespace {

// Build a flat command line string from argv with proper Windows quoting.
std::string build_cmdline(char **argv) {
  std::string cmdline;
  for (int i = 0; argv[i]; ++i) {
    if (i > 0) { cmdline += ' '; }
    std::string_view arg{ argv[i] };
    bool const needs_quote{ arg.empty() ||
                            arg.find_first_of(" \t\"") != std::string_view::npos };
    if (!needs_quote) {
      cmdline += arg;
      continue;
    }

    cmdline += '"';
    for (auto it = arg.begin();;) {
      int n_bs{ 0 };
      while (it != arg.end() && *it == '\\') {
        ++it;
        ++n_bs;
      }

      if (it == arg.end()) {
        cmdline.append(static_cast<size_t>(n_bs * 2), '\\');
        break;
      }

      if (*it == '"') {
        cmdline.append(static_cast<size_t>(n_bs * 2 + 1), '\\');
      } else {
        cmdline.append(static_cast<size_t>(n_bs), '\\');
      }
      cmdline += *it++;
    }
    cmdline += '"';
  }
  return cmdline;
}

// Build a double-null-terminated environment block for CreateProcessA.
std::string build_env_block(std::vector<std::string> const &env) {
  std::string block;
  for (auto const &e : env) {
    block.append(e);
    block.push_back('\0');
  }
  block.push_back('\0');  // double-null terminator
  return block;
}

// Spawn and wait; `quiet` puts every stdio stream on NUL instead of inheriting ours.
int spawn_and_wait(std::filesystem::path const &binary,
                   char **argv,
                   std::vector<std::string> const &env,
                   bool quiet) {
  auto cmdline{ build_cmdline(argv) };
  auto env_block{ build_env_block(env) };

  STARTUPINFOA si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};

  SECURITY_ATTRIBUTES inheritable{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
  HANDLE const nul{ quiet ? CreateFileA("NUL",
                                        GENERIC_READ | GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        &inheritable,
                                        OPEN_EXISTING,
                                        0,
                                        nullptr)
                          : INVALID_HANDLE_VALUE };
  if (nul != INVALID_HANDLE_VALUE) {
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = si.hStdOutput = si.hStdError = nul;
  }

  BOOL const started{ CreateProcessA(binary.string().c_str(),
                                     cmdline.data(),
                                     nullptr,
                                     nullptr,
                                     TRUE,
                                     0,
                                     env_block.data(),
                                     nullptr,
                                     &si,
                                     &pi) };
  DWORD const err{ GetLastError() };
  if (nul != INVALID_HANDLE_VALUE) { CloseHandle(nul); }
  if (!started) { throw_runtime_error({ "exec_process: CreateProcess failed: ", err }); }

  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD exit_code{};
  GetExitCodeProcess(pi.hProcess, &exit_code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);

  return static_cast<int>(exit_code);
}

}  // namespace

int exec_process(std::filesystem::path const &binary,
                 char **argv,
                 std::vector<std::string> env) {
  return spawn_and_wait(binary, argv, env, false);
}

int run_process_quiet(std::filesystem::path const &binary,
                      char **argv,
                      std::vector<std::string> env) {
  return spawn_and_wait(binary, argv, env, true);
}

std::string_view exe_suffix() { return ".exe"; }

std::filesystem::path exe_name(std::string_view base) {
  return std::filesystem::path{ std::string{ base } + ".exe" };
}

}  // namespace envy::platform
