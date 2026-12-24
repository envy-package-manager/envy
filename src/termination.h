#pragma once

#include "util.h"

#include <filesystem>
#include <optional>

#ifndef _WIN32
#include <sys/types.h>
#endif

namespace envy {

// On an ending signal or console event: end every script and all it started, delete the
// listed temp paths (not on Windows), show the cursor, exit 128 + the signal.
void termination_handler_install();

// Put back the signal dispositions envy inherited, ahead of an exec: an ignored SIGPIPE
// survives exec, so a tool behind `| head` would never die. POSIX only.
void termination_restore_inherited();

// Whether a shell left this process running and went on, which it marks by an ignored
// SIGINT. Never on Windows, where nothing marks one.
bool termination_in_background();

// Keep the handler off this thread, so that it can wait for something the thread does.
void termination_block_signals();

// List what `create` makes for the handler to delete, with no moment in between: a file,
// or a directory once empty. `slot` stays null if there is no room, or on Windows.
struct temp_slot;
std::filesystem::path termination_list_temp(function_ref<std::filesystem::path()> create,
                                            temp_slot *&slot);
void termination_unlist_temp(temp_slot *slot);

#ifndef _WIN32
// One script envy is running, in a fixed table the signal handler reads. At most 512 run
// at once; the next waits for one to end.
class live_script : unmovable {
 public:
  struct slot;

  live_script();
  ~live_script();  // kills a child not waited for, and all it started

  // fork(), with no moment at which a signal could miss the child. It has the dispositions
  // envy inherited, but SIGINT's default; a detached one leads a session, with no
  // terminal.
  pid_t fork(bool detached);

  // The child's waitpid status, or nullopt while it runs and `block` is false. A detached
  // child that failed has taken everything in its session, whatever the group, with it.
  std::optional<int> wait(bool block);

 private:
  void kill();
  int reap();

  slot &slot_;
};
#endif

}  // namespace envy
