#pragma once

#include "util.h"

#include <cstddef>

namespace envy {

// worker(0) .. worker(n - 1) at once, 0 on the calling thread; returns when all have, then
// rethrows the first exception. Where the host refuses a thread, the workers it has carry
// on alone, so any one of them must be able to finish the job: take from a queue, not a share.
void parallel_workers(unsigned n, function_ref<void(unsigned)> worker);

// fn(i) for each i < count, at most `workers` at a time. After one throws, no more start.
void parallel_for(std::size_t count,
                  unsigned workers,
                  function_ref<void(std::size_t)> fn);

#ifdef ENVY_UNIT_TEST
inline void (*parallel_spawn_hook)(unsigned worker){ nullptr };  // throws for a refusal
#endif

}  // namespace envy
