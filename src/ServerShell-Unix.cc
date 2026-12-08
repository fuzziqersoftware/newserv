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

static int new_stdin_fd() {
  int stdin_fd = fileno(stdin);

  if (isatty(stdin_fd)) {
    const char* path = ttyname(stdin_fd);
    if (!path) {
      throw std::system_error(errno, std::generic_category(), "ttyname");
    }
    int fd = open(path, O_RDONLY | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) {
      throw std::system_error(errno, std::generic_category(), "open(...)");
    }
    return fd;

  } else { // Not a terminal - likely a pipe or regular file
    int fd = fcntl(stdin_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
      throw std::system_error(errno, std::generic_category(), "fcntl(...)");
    }
    return fd;
  }
}

ServerShell::ServerShell(ServerState* state)
    : state(state), stdin_r(asio::posix::stream_descriptor(*this->state->io_context, new_stdin_fd())) {
  asio::co_spawn(*this->state->io_context, this->task_fn(), asio::detached);
}

ServerShell::~ServerShell() {}

asio::awaitable<void> ServerShell::task_fn() {
  for (;;) {
    phosg::fwrite_fmt(stdout, "newserv> ");
    fflush(stdout);

    std::string command = co_await this->stdin_r.read_line();
    if (command.empty()) { // EOF was received
      fputc('\n', stderr);
      this->state->io_context->stop();
      break;
    }
    phosg::strip_whitespace(command);

    try {
      auto lines = co_await ShellCommand::dispatch_str(this->state, command);
      for (const auto& line : lines) {
        phosg::fwrite_fmt(stdout, "{}\n", line);
      }
    } catch (const exit_shell&) {
      this->state->io_context->stop();
      break;
    } catch (const std::exception& e) {
      phosg::fwrite_fmt(stderr, "FAILED: {}\n", e.what());
    }
  }
}
