#pragma once

#include "util.h"

#include <cstdlib>
#include <optional>
#include <string>

namespace envy {

// Unit tests only: one env var set (null unsets it) for the length of a scope, restoring
// whatever was inherited. Windows has no empty variable, so "" unsets it there.
class test_env_scope : unmovable {
 public:
  test_env_scope(char const *name, char const *value) : name_{ name } {
    if (char const *prev{ std::getenv(name) }) { saved_ = prev; }
    put(name, value);
  }
  ~test_env_scope() { put(name_, saved_ ? saved_->c_str() : nullptr); }

 private:
  static void put(char const *name, char const *value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) {
      setenv(name, value, 1);
    } else {
      unsetenv(name);
    }
#endif
  }

  char const *name_;
  std::optional<std::string> saved_;
};

}  // namespace envy
