#include "ServerShell.hh"

#include <stdio.h>

#include <phosg/Random.hh>
#include <phosg/Strings.hh>

#include "ChatCommands.hh"
#include "ReceiveCommands.hh"
#include "SendCommands.hh"
#include "ServerState.hh"
#include "ShellCommands.hh"
#include "StaticGameData.hh"

ServerShell::ServerShell(ServerState* state) : state(state), th(&ServerShell::thread_fn, this) {}

ServerShell::~ServerShell() {
  if (this->th.joinable()) {
    this->th.join();
  }
}

void ServerShell::thread_fn() {
  for (;;) {
    phosg::fwrite_fmt(stdout, "newserv> ");
    fflush(stdout);
    std::string command;
    uint64_t read_start_usecs = phosg::now();
    try {
      command = phosg::fgets(stdin);
    } catch (const phosg::io_error& e) {
      // Cygwin sometimes causes fgets() to fail with errno -1 when the terminal window is resized. We ignore these
      // events unless the read failed immediately (which probably means it would fail again if we retried immediately)
      if (phosg::now() - read_start_usecs < 1000000 || e.error != -1) {
        throw;
      }
      phosg::log_warning_f("I/O error reading from terminal: {} ({})", e.what(), e.error);
      continue;
    }

    // If command is empty (not even a \n), it's probably EOF
    if (command.empty()) {
      fputc('\n', stderr);
      this->state->io_context->stop();
      return;
    }

    phosg::strip_trailing_whitespace(command);
    phosg::strip_leading_whitespace(command);

    try {
      // NOCOMMIT: something is wrong here... are we passing results back incorrectly? Saw std::bad_alloc once, and a crash another time
      std::promise<std::deque<std::string>> promise;
      auto future = promise.get_future();

      asio::co_spawn(
          *this->state->io_context,
          [&]() mutable -> asio::awaitable<void> {
            try {
              promise.set_value(co_await ShellCommand::dispatch_str(this->state, command));
            } catch (...) {
              promise.set_exception(std::current_exception());
            }
          },
          asio::detached);

      for (const auto& line : future.get()) {
        phosg::fwrite_fmt(stdout, "{}\n", line);
      }
    } catch (const exit_shell&) {
      this->state->io_context->stop();
      return;
    } catch (const std::exception& e) {
      phosg::fwrite_fmt(stderr, "FAILED: {}\n", e.what());
    }
  }
}
