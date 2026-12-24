#pragma once

#include "util.h"

#include <filesystem>
#include <optional>

#ifndef _WIN32
#include <sys/types.h>
#endif

namespace envy {

// End envy on Ctrl-C, SIGTERM, SIGQUIT or SIGHUP (left alone if envy started with it
// ignored, as under nohup) or a Windows console event: stop every script, delete its temp
// file, show the cursor, exit 128 + the signal. Ctrl-Z stops the scripts with envy.
void termination_handler_install();

// Put back the signal dispositions envy inherited, ahead of an exec: an ignored SIGPIPE
// survives exec, so a tool behind `| head` would never die. POSIX only.
void termination_restore_inherited();

// Keep the handler off this thread, so that it can wait for something the thread does.
void termination_block_signals();

#ifndef _WIN32
// One script envy is running: its processes and its temp file, in a fixed table the signal
// handler reads. At most 512 run at once; the next waits for one to end.
class live_script : unmovable {
 public:
  struct slot;

  live_script();
  ~live_script();  // kills a child not waited for, deletes the file

  // The temp file to delete.
  void set_file(std::filesystem::path const &file);

  // fork(), with no moment at which a signal could miss the child. The child has envy's
  // inherited dispositions; a detached one leads a session of its own, with no terminal.
  pid_t fork(bool detached);

  // The child's waitpid status, or nullopt while it runs and `block` is false. A detached
  // child that failed has taken everything it started, bar other sessions, with it.
  std::optional<int> wait(bool block);

 private:
  void kill();
  int reap();

  slot &slot_;
};
#endif

}  // namespace envy
