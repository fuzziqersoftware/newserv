#pragma once

#include <stdlib.h>

#include <memory>
#include <string>
#include <variant>

#include "AsyncHTTPServer.hh"
#include "GameEvent.hh"

class ServerState;

class NewservHTTPClient : public HTTPClient {
public:
  using HTTPClient::HTTPClient;
  virtual ~NewservHTTPClient() = default;

  std::unordered_set<GameEventType> subscribed_event_types;
};

class HTTPServer : public AsyncHTTPServer<NewservHTTPClient> {
public:
  static constexpr size_t NUM_EVENT_TYPES = static_cast<size_t>(GameEventType::NUM_EVENT_TYPES);
  static const std::vector<std::string> ALL_EVENT_NAMES;

  explicit HTTPServer(ServerState* state);
  HTTPServer(const HTTPServer&) = delete;
  HTTPServer(HTTPServer&&) = delete;
  HTTPServer& operator=(const HTTPServer&) = delete;
  HTTPServer& operator=(HTTPServer&&) = delete;
  virtual ~HTTPServer() = default;

  void send_event_notification(GameEventType type, std::shared_ptr<const std::string> message);

  inline bool event_enabled(GameEventType type) const {
    return !this->subscribers_for_event_type(type).empty();
  }

protected:
  struct RawResponse {
    std::string content_type;
    std::string filename;
    std::string data;
  };
  struct SharedRawResponse {
    std::string content_type;
    std::string filename;
    std::shared_ptr<const std::string> data;
  };
  ServerState* state;
  std::array<std::unordered_set<std::shared_ptr<NewservHTTPClient>>, NUM_EVENT_TYPES> event_subscribers;
  HTTPRouter<std::variant<RawResponse, SharedRawResponse, std::shared_ptr<const phosg::JSON>>, NewservHTTPClient> router;

  inline std::unordered_set<std::shared_ptr<NewservHTTPClient>>& subscribers_for_event_type(GameEventType type) {
    return this->event_subscribers.at(static_cast<size_t>(type));
  }
  inline const std::unordered_set<std::shared_ptr<NewservHTTPClient>>& subscribers_for_event_type(
      GameEventType type) const {
    return this->event_subscribers.at(static_cast<size_t>(type));
  }

  virtual asio::awaitable<std::unique_ptr<HTTPResponse>> handle_request(
      std::shared_ptr<NewservHTTPClient> c, HTTPRequest&& req);
  virtual asio::awaitable<void> destroy_client(std::shared_ptr<NewservHTTPClient> c);
};
