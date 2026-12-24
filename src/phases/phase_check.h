#pragma once

#include "pkg_phase.h"

#include <string>
#include <utility>

namespace envy {

class engine;
struct pkg;

inline constexpr std::pair<char const *, pkg_phase> kPayloadVerbs[]{
  { "STAGE", pkg_phase::pkg_stage },
  { "BUILD", pkg_phase::pkg_build },
  { "INSTALL", pkg_phase::pkg_install },
};

void run_check_phase(pkg *p, engine &eng);

// Once the depot's archive of `p` proves unusable: gives up the entry while waiting for
// the shell its build may need, as check does first, then looks it up again. No lock is a
// hit.
void check_again_without_depot(pkg *p, engine &eng);

// Hex BLAKE3 of the canonical key, its dependencies' hashes and the DEFAULT_SHELL its
// scripts run in: the hash that names the package's cache entry.
std::string pkg_cache_hash(pkg const &p);

}  // namespace envy
