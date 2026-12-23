#include "parallel.h"

#include "tui.h"

#include "doctest.h"

#include <atomic>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace {

struct refuse_threads_from {
  explicit refuse_threads_from(unsigned first) {
    allowed = first;
    envy::parallel_spawn_hook = [](unsigned worker) {
      if (worker >= allowed) {
        throw std::system_error{ std::make_error_code(
            std::errc::resource_unavailable_try_again) };
      }
    };
  }
  ~refuse_threads_from() { envy::parallel_spawn_hook = nullptr; }

  static inline unsigned allowed{ 0 };
};

std::vector<int> visits(std::size_t count, unsigned workers) {
  std::vector<std::atomic<int>> seen(count);
  envy::parallel_for(count, workers, [&](std::size_t i) { ++seen[i]; });
  return { seen.begin(), seen.end() };
}

}  // namespace

TEST_CASE("parallel_for visits every index once") {
  CHECK(visits(0, 4).empty());
  CHECK(visits(1, 4) == std::vector<int>(1, 1));
  CHECK(visits(1000, 4) == std::vector<int>(1000, 1));
  CHECK(visits(5, 1) == std::vector<int>(5, 1));
}

TEST_CASE("parallel_for finishes when the host refuses threads") {
  for (unsigned const first : { 1u, 3u }) {
    CAPTURE(first);
    refuse_threads_from const refusal{ first };
    CHECK(visits(100, 8) == std::vector<int>(100, 1));
  }
}

TEST_CASE("parallel_for runs at most `workers` at once") {
  std::atomic<int> now{ 0 }, most{ 0 };
  envy::parallel_for(64, 3, [&](std::size_t) {
    int const running{ ++now };
    int seen{ most };
    while (running > seen && !most.compare_exchange_weak(seen, running)) {}
    std::this_thread::yield();
    --now;
  });
  CHECK(most <= 3);
}

TEST_CASE("parallel_for rethrows a failure and starts no more") {
  std::atomic<int> ran{ 0 };
  CHECK_THROWS_WITH_AS(envy::parallel_for(100000,
                                          4,
                                          [&](std::size_t i) {
                                            ++ran;
                                            if (i == 5) {
                                              throw std::runtime_error("item 5");
                                            }
                                          }),
                       "item 5",
                       std::runtime_error);
  CHECK(ran < 100000);
}

TEST_CASE("parallel_workers carries the caller's log context") {
  envy::tui::log_ctx_scope const scope{ "local.a@v1" };
  std::mutex mutex;
  std::vector<std::string> seen;
  envy::parallel_workers(3, [&](unsigned) {
    std::lock_guard const lock{ mutex };
    seen.push_back(envy::tui::log_ctx());
  });
  CHECK(seen == std::vector<std::string>(3, "local.a@v1"));
}
