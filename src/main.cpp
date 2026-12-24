#include "aws_util.h"
#include "cli.h"
#include "cmd.h"
#include "engine.h"
#include "env_ops.h"
#include "libgit2_util.h"
#include "platform.h"
#include "product_shim.h"
#include "reexec.h"
#include "shell.h"
#include "termination.h"
#include "tui.h"
#include "util.h"

#include <cerrno>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

// A closed descriptor 0-2 would go to the next file envy opens -- its trace, say -- which
// then takes what was meant for stdout. Held read-only, a write to it still fails.
void hold_stdio() {
#ifndef _WIN32
  int fd{ 0 };
  while (fd >= 0 && fd <= STDERR_FILENO) { fd = ::open("/dev/null", O_RDONLY); }
  if (fd >= 0) { ::close(fd); }
#endif
}

}  // namespace

int main(int argc, char *argv[]) {
  hold_stdio();

  // Not the user's: Lua's `<`, `%w` and number text follow the locale, which no package
  // key does. libarchive needs a UTF-8 one to convert entry names.
#ifdef _WIN32
  std::setlocale(LC_CTYPE, ".UTF8");
#else
  if (!std::setlocale(LC_CTYPE, "C.UTF-8")) { std::setlocale(LC_CTYPE, "en_US.UTF-8"); }
#endif
  envy::termination_handler_install();
  envy::platform::raise_open_file_limit();
  envy::tui::init();
  envy::shell_init();

  // A product shim's envy.bat passes only --project; the rest is in the environment.
  std::vector<std::string> shim_args;
  std::vector<char *> shim_argv;
  std::optional<std::vector<std::string>> shim;
  // Before the tui: a shim environment with no command line throws here, as does an
  // argument the code page can't hold (pre-1903).
  try {
    shim = envy::product_shim_take(argc, argv);
  } catch (std::exception const &e) {
    std::fprintf(stderr, "error: product shim: %s\n", e.what());
    return EXIT_FAILURE;
  }
  if (shim) {
    shim_args = std::move(*shim);
    for (auto &a : shim_args) { shim_argv.push_back(a.data()); }
    shim_argv.push_back(nullptr);
    argc = static_cast<int>(shim_args.size());
    argv = shim_argv.data();
  }

  auto args{ envy::cli_parse(argc, argv) };
  try {
    envy::tui::configure_trace_outputs(args.trace_outputs);
  } catch (std::exception const &e) {  // the tui, which would report it, isn't up yet
    std::fprintf(stderr, "error: %s\n", e.what());
    return EXIT_FAILURE;
  }

  std::optional<envy::exec_request> exec;
  int const rc{ [&] {
    envy::tui::scope tui_scope{ args.verbosity, args.decorated_logging };
    envy::aws_shutdown_guard aws_guard;
    envy::libgit2_scope git_guard;

    if (!args.cli_output.empty()) {
      if (!args.cmd_cfg.has_value()) {
        envy::tui::error("%s", args.cli_output.c_str());
        return EXIT_FAILURE;
      }
      envy::tui::info("%s", args.cli_output.c_str());
    }

    if (!args.cmd_cfg.has_value()) { return EXIT_FAILURE; }

    try {
      auto cmd{ envy::visit(
          [&args](auto const &cfg) { return envy::cmd::create(cfg, args.cache_root); },
          *args.cmd_cfg) };

      cmd->execute();
    } catch (envy::reexec_request const &rr) {
      envy::aws_shutdown();  // aws-c-io's sockets and pipes aren't close-on-exec
      try {
        return envy::reexec_exec(rr, argv);
      } catch (std::exception const &ex) {  // nothing outside this handler catches it
        envy::tui::error("%s", ex.what());
        return EXIT_FAILURE;
      }
    } catch (envy::exec_request &er) {
      exec = std::move(er);
    } catch (envy::run_failures const &ex) {
      for (auto const &error : ex.unsaid) { envy::tui::error("%s", error.c_str()); }
      return EXIT_FAILURE;
    } catch (std::exception const &ex) {
      envy::tui::error("%s", ex.what());
      return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
  }() };
  if (int const err{ envy::tui::stdout_error() }; err && rc == EXIT_SUCCESS && !exec) {
    if (err != EPIPE) {  // a reader that left, `| head`, knows
      std::fprintf(stderr, "error: failed to write stdout: %s\n", std::strerror(err));
    }
    return EXIT_FAILURE;
  }
  if (!exec) { return rc; }

  // Everything above is torn down: the cursor is back, the rows are final, no thread left.
  try {
    envy::env_write_process(exec->from, exec->to);
    return envy::shell_exec(exec->argv);  // POSIX: returns only by throwing
  } catch (std::exception const &ex) {
    std::fprintf(stderr, "envy: %s\n", ex.what());
    return EXIT_FAILURE;
  }
}
