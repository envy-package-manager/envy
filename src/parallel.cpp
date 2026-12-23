#include "parallel.h"

#include "tui.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace envy {

void parallel_workers(unsigned n, function_ref<void(unsigned)> worker) {
  std::string const log_ctx{ tui::log_ctx() };  // thread-local, so each worker reopens it
  std::mutex mutex;
  std::exception_ptr first;
  auto const run{ [&](unsigned i) {
    try {
      worker(i);
    } catch (...) {
      std::lock_guard const lock{ mutex };
      if (!first) { first = std::current_exception(); }
    }
  } };

  std::vector<std::thread> others;
  others.reserve(n);
  try {
    for (unsigned i{ 1 }; i < n; ++i) {
#ifdef ENVY_UNIT_TEST
      if (parallel_spawn_hook) { parallel_spawn_hook(i); }
#endif
      others.emplace_back([&, i] {
        tui::log_ctx_scope const scope{ log_ctx };
        run(i);
      });
    }
  } catch (std::exception const &) {}  // out of threads: slower, not wrong
  run(0);
  for (auto &t : others) { t.join(); }
  if (first) { std::rethrow_exception(first); }
}

void parallel_for(std::size_t count,
                  unsigned workers,
                  function_ref<void(std::size_t)> fn) {
  std::atomic<std::size_t> next{ 0 };
  parallel_workers(static_cast<unsigned>(std::min<std::size_t>(count, workers)),
                   [&](unsigned) {
                     try {
                       for (std::size_t i{ next.fetch_add(1) }; i < count;
                            i = next.fetch_add(1)) {
                         fn(i);
                       }
                     } catch (...) {
                       next.store(count);
                       throw;
                     }
                   });
}

}  // namespace envy
