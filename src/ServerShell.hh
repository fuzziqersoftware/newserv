#pragma once

#include <memory>
#include <string>

#include "ServerState.hh"

class ServerShell : public std::enable_shared_from_this<ServerShell> {
public:
  explicit ServerShell(ServerState* state);
  ServerShell(const ServerShell&) = delete;
  ServerShell(ServerShell&&) = delete;
  ServerShell& operator=(const ServerShell&) = delete;
  ServerShell& operator=(ServerShell&&) = delete;
  ~ServerShell();

protected:
  ServerState* state;
#ifdef PHOSG_WINDOWS
  std::thread th;
  void thread_fn();
#else
  AsyncStreamReader<asio::posix::stream_descriptor> stdin_r;
  asio::awaitable<void> task_fn();
#endif
};
