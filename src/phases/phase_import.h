#pragma once

#include "cache.h"
#include "tui.h"

#include <filesystem>
#include <string>

namespace envy {

class engine;
struct pkg;

void run_import_phase(pkg *p, engine &eng);

// What a depot archive put in its entry: the whole package (pkg/), the fetched inputs the
// build phases continue from (fetch/), or nothing either one could use.
enum class depot_import { PKG, FETCH, NOTHING };

// Extracts a depot archive into `lock`'s entry whole or not at all: into work/import/,
// then its pkg/ or fetch/ renamed over the entry's. Throws on any failure, leaving no
// work/import/ and nothing of the archive in pkg/ or fetch/, both of which still exist.
// FETCH leaves the entry marked imported; a fetch/ it began to clear is not.
depot_import depot_import_archive(std::filesystem::path const &archive,
                                  cache::scoped_entry_lock &lock,
                                  tui::section_handle section,
                                  std::string const &identity,
                                  std::string const &name);

}  // namespace envy
