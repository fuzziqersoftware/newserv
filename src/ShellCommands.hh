#pragma once

#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "ServerState.hh"

class exit_shell : public std::runtime_error {
public:
  exit_shell();
  ~exit_shell() = default;
};

struct ShellCommand {
  struct Context {
    ServerState* s;
    std::string command;
    std::string args;
    std::string session_name;

    std::deque<std::string> ret;

    std::shared_ptr<Client> get_client() const;
    std::shared_ptr<Client> get_proxy_client() const;

    void warn_if_immutable();
  };

  using SyncHandler = void (*)(Context&);
  using AsyncHandler = asio::awaitable<void> (*)(Context&);
  using Handler = std::variant<SyncHandler, AsyncHandler>;

  const char* name;
  const char* help_text;
  Handler run;

  static std::vector<const ShellCommand*> commands_by_order;
  static std::unordered_map<std::string, const ShellCommand*> commands_by_name;

  ShellCommand(const char* name, const char* help_text, Handler run);

  static asio::awaitable<std::deque<std::string>> dispatch_str(ServerState* s, const std::string& command);
  static asio::awaitable<void> dispatch(Context& args);
};
