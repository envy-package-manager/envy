// Platform-agnostic half of platform.h: logic that drives the per-OS hooks in
// platform_posix.cpp / platform_win.cpp but has no OS-specific code itself.

#include "platform.h"

#include "parallel.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace envy::platform {

namespace {

// A directory is the unit of work: one queue entry per directory, tagged with
// the root it belongs to. Fan-out is the queue itself — every worker both
// enumerates and accumulates, folding a directory's files into a stack-local
// dir_size and committing three fetch_adds once per directory. A dedicated
// accumulator stage would cost more in queueing than the integer adds it
// batches, and metadata reads (getdents/FindNextFile) are the only real
// latency, so every thread should be issuing one.
struct work_item {
  dir_scan_string dir;
  std::size_t root{ 0 };
};

struct root_total {
  std::atomic<std::uint64_t> bytes{ 0 };
  std::atomic<std::uint64_t> files{ 0 };
  std::atomic<std::uint64_t> dirs{ 0 };
};

constexpr std::chrono::milliseconds kProgressInterval{ 50 };

class scan_pool : unmovable {
 public:
  scan_pool(std::vector<std::filesystem::path> const &roots,
            unsigned threads,
            dir_scan_progress progress)
      : totals_(roots.size()), progress_{ progress } {
    queue_.reserve(roots.size());
    for (std::size_t i{ 0 }; i < roots.size(); ++i) {
      queue_.push_back({ dir_scan_root(roots[i]), i });
    }
    pending_ = queue_.size();
    if (!pending_) { return; }

    unsigned const hw{ std::thread::hardware_concurrency() };
    unsigned const n{ threads ? threads : (hw ? hw : 4u) };

    parallel_workers(n, [this](unsigned) { run(); });
  }

  std::vector<dir_size> results() const {
    std::vector<dir_size> out;
    out.reserve(totals_.size());
    for (auto const &t : totals_) {
      out.push_back({ t.bytes.load(), t.files.load(), t.dirs.load() });
    }
    return out;
  }

 private:
  void run() {
    for (;;) {
      work_item item;
      {
        std::unique_lock<std::mutex> lock{ mutex_ };
        cv_.wait(lock, [this] { return !queue_.empty() || done_; });
        if (queue_.empty()) { return; }
        item = std::move(queue_.back());  // LIFO: siblings stay hot in the cache
        queue_.pop_back();
      }

      dir_size acc{};
      dir_scan_one(item.dir, acc, [this, root = item.root](dir_scan_string child) {
        std::lock_guard<std::mutex> lock{ mutex_ };
        queue_.push_back({ std::move(child), root });
        ++pending_;        // bumped before the parent's decrement, so pending_ only
        cv_.notify_one();  // reaches zero when the whole forest is drained
      });

      auto &total{ totals_[item.root] };
      total.bytes.fetch_add(acc.bytes);
      total.files.fetch_add(acc.files);
      total.dirs.fetch_add(acc.dirs);

      // Snapshot under the lock, report outside it: the callback is arbitrary work, and
      // every other worker needs this mutex once per directory.
      dir_size snapshot{};
      bool report{ false };
      {
        std::lock_guard<std::mutex> lock{ mutex_ };
        running_.bytes += acc.bytes;
        running_.files += acc.files;
        running_.dirs += acc.dirs;

        if (progress_) {
          if (auto const now{ std::chrono::steady_clock::now() };
              now - last_report_ >= kProgressInterval) {
            last_report_ = now;
            snapshot = running_;
            report = true;
          }
        }

        if (!--pending_) {
          done_ = true;
          cv_.notify_all();
        }
      }

      if (report) { progress_(snapshot); }
    }
  }

  std::vector<root_total> totals_;
  dir_scan_progress progress_;
  dir_size running_{};
  std::chrono::steady_clock::time_point last_report_{};
  std::vector<work_item> queue_;
  std::size_t pending_{ 0 };
  bool done_{ false };
  std::mutex mutex_;
  std::condition_variable cv_;
};

}  // namespace

std::vector<dir_size> dir_sizes(std::vector<std::filesystem::path> const &roots,
                                unsigned threads,
                                dir_scan_progress progress) {
  return scan_pool{ roots, threads, progress }.results();
}

std::filesystem::path create_unique_temp_dir(std::string_view prefix) {
  return create_unique_dir(std::filesystem::temp_directory_path(), prefix);
}

symlink_refusal symlinks_refused(std::filesystem::path const &dir) {
  if (char const *hook{ std::getenv("ENVY_TEST_NO_SYMLINKS") }) {
    return std::string_view{ hook } == "volume" ? symlink_refusal::VOLUME
                                                : symlink_refusal::ACCOUNT;
  }
  // Probed under the lock, so packages extracting at once probe a volume once.
  static std::mutex mutex;
  static std::vector<std::pair<std::string, symlink_refusal>> probed;  // a volume or two
  std::string key{ volume_key(dir) };
  std::lock_guard const lock{ mutex };
  for (auto const &[volume, why] : probed) {
    if (volume == key) { return why; }
  }
  return probed.emplace_back(std::move(key), symlink_probe(dir)).second;
}

bool flush_files(std::filesystem::path const &dir, child_names skip, std::size_t most) {
  namespace fs = std::filesystem;
  constexpr unsigned kFlushers{ 4 };  // macOS gets slower past it, even on 9000 files
#ifdef _WIN32
  constexpr bool kDirs{ false };  // NTFS logs names in order, so a marker's comes last
#else
  constexpr bool kDirs{ true };  // the names of files, and links whole
#endif
  auto const root{ dir_scan_root(fs::absolute(dir)) };
  std::vector<fs::path> files;
  if constexpr (kDirs) { files.push_back(root); }
  std::error_code ec;
  fs::recursive_directory_iterator it{ root, ec };
  while (!ec && it != fs::recursive_directory_iterator{}) {
    auto const type{ it->symlink_status(ec).type() };
    if (ec) { break; }
    if (it.depth() == 0 && std::ranges::any_of(skip, [&](std::string_view name) {
          return it->path().filename() == name;
        })) {
      it.disable_recursion_pending();
    } else if (type == fs::file_type::regular ||
               (kDirs && type == fs::file_type::directory)) {
      if (files.size() == most) { return false; }
      files.push_back(it->path());
    }
    it.increment(ec);
  }
  if (ec) { throw_system_error(ec.value(), ec.category(), { "Failed to flush: ", dir }); }
  if (files.empty()) { return true; }

  parallel_for(files.size(), kFlushers, [&](std::size_t i) {
    flush_file(files[i], false);
  });
  flush_file(files.front(), true);  // one speaks for them all
  return true;
}

void throw_symlink_unavailable(std::string_view package,
                               std::string_view entry,
                               symlink_refusal why,
                               std::filesystem::path const &dir) {
  std::string msg{ package };
  if (!msg.empty()) { msg += ": "; }
  msg.append("cannot create symbolic link ").append(entry);
  msg += why == symlink_refusal::VOLUME
             ? ": " + dir.string() +
                   " is on a volume without symbolic links (FAT, exFAT, some network "
                   "shares). envy keeps a payload's symlinks as symlinks, so write it "
                   "to a volume that has them (the cache moves with --cache-root or "
                   "ENVY_CACHE_ROOT), then run it again."
             : ": this Windows account may not create symbolic links. envy keeps a "
               "payload's symlinks as symlinks, so turn on Developer Mode (Settings > "
               "System > For developers) or run envy from an elevated prompt, then run "
               "it again.";
  throw symlink_unavailable{ msg };
}

}  // namespace envy::platform
