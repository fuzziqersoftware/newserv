#include "AsyncHTTPServer.hh"

#include <inttypes.h>
#include <stdlib.h>

#include <phosg/Encoding.hh>
#include <phosg/Network.hh>
#include <phosg/Time.hh>
#include <string>
#include <vector>

#include "AsyncUtils.hh"
#include "Loggers.hh"
#include "Revision.hh"
#include "Server.hh"

static const std::unordered_map<int, const char*> explanation_for_response_code{
    {100, "Continue"},
    {101, "Switching Protocols"},
    {102, "Processing"},
    {200, "OK"},
    {201, "Created"},
    {202, "Accepted"},
    {203, "Non-Authoritative Information"},
    {204, "No Content"},
    {205, "Reset Content"},
    {206, "Partial Content"},
    {207, "Multi-Status"},
    {208, "Already Reported"},
    {226, "IM Used"},
    {300, "Multiple Choices"},
    {301, "Moved Permanently"},
    {302, "Found"},
    {303, "See Other"},
    {304, "Not Modified"},
    {305, "Use Proxy"},
    {307, "Temporary Redirect"},
    {308, "Permanent Redirect"},
    {400, "Bad Request"},
    {401, "Unathorized"},
    {402, "Payment Required"},
    {403, "Forbidden"},
    {404, "Not Found"},
    {405, "Method Not Allowed"},
    {406, "Not Acceptable"},
    {407, "Proxy Authentication Required"},
    {408, "Request Timeout"},
    {409, "Conflict"},
    {410, "Gone"},
    {411, "Length Required"},
    {412, "Precondition Failed"},
    {413, "Request Entity Too Large"},
    {414, "Request-URI Too Long"},
    {415, "Unsupported Media Type"},
    {416, "Requested Range Not Satisfiable"},
    {417, "Expectation Failed"},
    {418, "I\'m a Teapot"},
    {420, "Enhance Your Calm"},
    {422, "Unprocessable Entity"},
    {423, "Locked"},
    {424, "Failed Dependency"},
    {426, "Upgrade Required"},
    {428, "Precondition Required"},
    {429, "Too Many Requests"},
    {431, "Request Header Fields Too Large"},
    {444, "No Response"},
    {449, "Retry With"},
    {451, "Unavailable For Legal Reasons"},
    {500, "Internal Server Error"},
    {501, "Not Implemented"},
    {502, "Bad Gateway"},
    {503, "Service Unavailable"},
    {504, "Gateway Timeout"},
    {505, "HTTP Version Not Supported"},
    {506, "Variant Also Negotiates"},
    {507, "Insufficient Storage"},
    {508, "Loop Detected"},
    {509, "Bandwidth Limit Exceeded"},
    {510, "Not Extended"},
    {511, "Network Authentication Required"},
    {598, "Network Read Timeout Error"},
    {599, "Network Connect Timeout Error"},
};

template <>
HTTPRequest::Method phosg::enum_for_name<HTTPRequest::Method>(const std::string& name) {
  if (name == "GET") {
    return HTTPRequest::Method::GET;
  } else if (name == "POST") {
    return HTTPRequest::Method::POST;
  } else if (name == "DELETE") {
    return HTTPRequest::Method::DELETE;
  } else if (name == "HEAD") {
    return HTTPRequest::Method::HEAD;
  } else if (name == "PATCH") {
    return HTTPRequest::Method::PATCH;
  } else if (name == "PUT") {
    return HTTPRequest::Method::PUT;
  } else if (name == "UPDATE") {
    return HTTPRequest::Method::UPDATE;
  } else if (name == "OPTIONS") {
    return HTTPRequest::Method::OPTIONS;
  } else if (name == "CONNECT") {
    return HTTPRequest::Method::CONNECT;
  } else if (name == "TRACE") {
    return HTTPRequest::Method::TRACE;
  } else {
    throw HTTPError(400, "Unknown request method");
  }
}

template <>
const char* phosg::name_for_enum<HTTPRequest::Method>(HTTPRequest::Method method) {
  switch (method) {
    case HTTPRequest::Method::GET:
      return "GET";
    case HTTPRequest::Method::POST:
      return "POST";
    case HTTPRequest::Method::DELETE:
      return "DELETE";
    case HTTPRequest::Method::HEAD:
      return "HEAD";
    case HTTPRequest::Method::PATCH:
      return "PATCH";
    case HTTPRequest::Method::PUT:
      return "PUT";
    case HTTPRequest::Method::UPDATE:
      return "UPDATE";
    case HTTPRequest::Method::OPTIONS:
      return "OPTIONS";
    case HTTPRequest::Method::CONNECT:
      return "CONNECT";
    case HTTPRequest::Method::TRACE:
      return "TRACE";
  }
  throw HTTPError(400, "Unknown request method");
}

HTTPError::HTTPError(int code, const std::string& what)
    : std::runtime_error(what), code(code) {}

const std::string* HTTPRequest::get_header(const std::string& name) const {
  auto its = this->headers.equal_range(name);
  if (its.first == its.second) {
    return nullptr;
  }
  const std::string* ret = &its.first->second;
  its.first++;
  if (its.first != its.second) {
    throw std::out_of_range("Header appears multiple times: " + name);
  }
  return ret;
}

const std::string* HTTPRequest::get_query_param(const std::string& name) const {
  auto its = this->query_params.equal_range(name);
  if (its.first == its.second) {
    return nullptr;
  }
  const std::string* ret = &its.first->second;
  its.first++;
  if (its.first != its.second) {
    throw std::out_of_range("Query parameter appears multiple times: " + name);
  }
  return ret;
}

static void url_decode_inplace(std::string& s) {
  size_t write_offset = 0, read_offset = 0;
  for (; read_offset < s.size(); write_offset++) {
    if ((s[read_offset] == '%') && (read_offset < s.size() - 2)) {
      s[write_offset] =
          static_cast<char>(phosg::value_for_hex_char(s[read_offset + 1]) << 4) |
          static_cast<char>(phosg::value_for_hex_char(s[read_offset + 2]));
      read_offset += 3;
    } else if (s[read_offset] == '+') {
      s[write_offset] = ' ';
      read_offset++;
    } else {
      s[write_offset] = s[read_offset];
      read_offset++;
    }
  }
  s.resize(write_offset);
}

HTTPClient::HTTPClient(asio::ip::tcp::socket&& sock)
    : r(std::move(sock)), send_buffer_nonempty_signal(r.get_stream().get_executor()) {}

asio::awaitable<HTTPRequest> HTTPClient::recv_http_request(size_t max_line_size, size_t max_body_size) {
  HTTPRequest req;
  std::string request_line = co_await this->r.read_line("\n", max_line_size);
  if (request_line.ends_with('\n')) {
    request_line.pop_back();
  }
  if (request_line.ends_with('\r')) {
    request_line.pop_back();
  }
  auto line_tokens = phosg::split(request_line, ' ');
  if (line_tokens.size() != 3) {
    if (request_line.size() > 0x100) {
      std::string_view v{request_line};
      throw std::runtime_error(std::format("Invalid HTTP request line: {}...", phosg::format_data_string(v.substr(0, 0x100))));
    } else {
      throw std::runtime_error(std::format("Invalid HTTP request line: {}", phosg::format_data_string(request_line)));
    }
  }
  const auto& method_token = line_tokens[0];
  if (method_token == "GET") {
    req.method = HTTPRequest::Method::GET;
  } else if (method_token == "POST") {
    req.method = HTTPRequest::Method::POST;
  } else if (method_token == "DELETE") {
    req.method = HTTPRequest::Method::DELETE;
  } else if (method_token == "HEAD") {
    req.method = HTTPRequest::Method::HEAD;
  } else if (method_token == "PATCH") {
    req.method = HTTPRequest::Method::PATCH;
  } else if (method_token == "PUT") {
    req.method = HTTPRequest::Method::PUT;
  } else if (method_token == "UPDATE") {
    req.method = HTTPRequest::Method::UPDATE;
  } else if (method_token == "OPTIONS") {
    req.method = HTTPRequest::Method::OPTIONS;
  } else if (method_token == "CONNECT") {
    req.method = HTTPRequest::Method::CONNECT;
  } else if (method_token == "TRACE") {
    req.method = HTTPRequest::Method::TRACE;
  } else {
    throw HTTPError(400, "Unknown request method");
  }

  req.http_version = std::move(line_tokens[2]);

  size_t fragment_start_offset = line_tokens[1].find('#');
  if (fragment_start_offset != std::string::npos) {
    req.fragment = line_tokens[1].substr(fragment_start_offset + 1);
    line_tokens[1].resize(fragment_start_offset);
  }

  size_t query_start_offset = line_tokens[1].find('?');
  std::string query;
  if (query_start_offset != std::string::npos) {
    query = line_tokens[1].substr(query_start_offset + 1);
    line_tokens[1].resize(query_start_offset);
  }

  req.path = std::move(line_tokens[1]);
  if (req.path.empty()) {
    throw std::runtime_error("request path is missing");
  }

  auto query_tokens = phosg::split(query, '&');
  for (auto& token : query_tokens) {
    size_t equals_pos = token.find('=');
    if (equals_pos == std::string::npos) {
      url_decode_inplace(token);
      req.query_params.emplace(std::move(token), "");
    } else {
      std::string key = token.substr(0, equals_pos);
      std::string value = token.substr(equals_pos + 1);
      url_decode_inplace(key);
      url_decode_inplace(value);
      req.query_params.emplace(std::move(key), std::move(value));
    }
  }

  auto prev_header_it = req.headers.end();
  for (;;) {
    std::string line = co_await this->r.read_line("\n", max_line_size);
    if (line.ends_with('\n')) {
      line.pop_back();
    }
    if (line.ends_with('\r')) {
      line.pop_back();
    }
    if (line.empty()) {
      break;
    }
    if (line[0] == ' ' || line[0] == '\t') {
      if (prev_header_it == req.headers.end()) {
        throw std::runtime_error("received header continuation line before any header");
      } else {
        phosg::strip_whitespace(line);
        prev_header_it->second.append(1, ' ');
        prev_header_it->second += line;
      }
    } else {
      size_t colon_pos = line.find(':');
      if (colon_pos == std::string::npos) {
        throw std::runtime_error("malformed header line");
      }
      std::string key = line.substr(0, colon_pos);
      std::string value = line.substr(colon_pos + 1);
      phosg::strip_whitespace(key);
      phosg::strip_whitespace(value);
      prev_header_it = req.headers.emplace(phosg::tolower(key), std::move(value));
    }
  }

  auto transfer_encoding_header = req.get_header("transfer-encoding");
  if (transfer_encoding_header && phosg::tolower(*transfer_encoding_header) == "chunked") {
    std::deque<std::string> chunks;
    size_t total_data_bytes = 0;
    for (;;) {
      auto line = co_await this->r.read_line("\n", 0x20);
      if (line.ends_with('\n')) {
        line.pop_back();
      }
      if (line.ends_with('\r')) {
        line.pop_back();
      }
      size_t parse_offset = 0;
      size_t chunk_size = stoull(line, &parse_offset, 16);
      if (parse_offset != line.size()) {
        throw HTTPError(400, "Invalid chunk header during chunked encoding");
      }
      total_data_bytes += chunk_size;
      if (total_data_bytes > max_body_size) {
        throw HTTPError(400, "Request data size too large");
      }
      chunks.emplace_back(co_await this->r.read_data(chunk_size));
      auto after_chunk_data = co_await this->r.read_line("\r\n", 0x20);
      if (after_chunk_data != "\r\n") {
        throw HTTPError(400, "Incorrect trailing sequence after chunk data");
      }
      if (chunk_size == 0) {
        break;
      }
    }
    req.data = phosg::join(chunks, "");
  } else {
    auto content_length_header = req.get_header("content-length");
    size_t content_length = content_length_header ? stoull(*content_length_header) : 0;
    if (content_length > max_body_size) {
      throw HTTPError(400, "Request data size too large");
    } else if (content_length > 0) {
      req.data = co_await this->r.read_data(content_length);
    }
  }

  co_return req;
}

asio::awaitable<void> HTTPClient::send_http_response(const HTTPResponse& resp) {
  std::vector<asio::const_buffer> bufs;

  auto response_line = std::format("{} {} {}\r\n",
      resp.http_version, resp.response_code, explanation_for_response_code.at(resp.response_code));
  bufs.emplace_back(asio::const_buffer(response_line.data(), response_line.size()));

  std::vector<std::string> header_lines;
  header_lines.reserve(resp.headers.size());
  for (const auto& it : resp.headers) {
    header_lines.emplace_back(std::format("{}: {}\r\n", it.first, it.second));
    bufs.emplace_back(asio::const_buffer(header_lines.back().data(), header_lines.back().size()));
  }

  std::string content_length_header;
  if (resp.shared_data) {
    content_length_header = std::format("Content-Length: {}\r\n", resp.shared_data->size());
  } else if (!resp.data.empty()) {
    content_length_header = std::format("Content-Length: {}\r\n", resp.data.size());
  }
  if (!content_length_header.empty()) {
    bufs.emplace_back(asio::const_buffer(content_length_header.data(), content_length_header.size()));
  }

  bufs.emplace_back(asio::const_buffer("\r\n", 2));

  if (resp.shared_data) {
    bufs.emplace_back(asio::const_buffer(resp.shared_data->data(), resp.shared_data->size()));
  } else if (!resp.data.empty()) {
    bufs.emplace_back(asio::const_buffer(resp.data.data(), resp.data.size()));
  }

  co_await asio::async_write(this->r.get_stream(), bufs, asio::use_awaitable);
}

asio::awaitable<WebSocketMessage> HTTPClient::recv_websocket_message(size_t max_data_size) {
  WebSocketMessage prev_msg;
  bool prev_msg_present = false;

  while (!this->should_disconnect && this->r.get_stream().is_open()) {
    WebSocketMessage msg;

    // We need at most 10 bytes to determine if there's a valid frame, or as little as 2
    co_await this->r.read_data_into(msg.header, 2);

    // Get the payload size
    msg.opcode = msg.header[0] & 0x0F;
    bool has_mask = msg.header[1] & 0x80;
    size_t payload_size = msg.header[1] & 0x7F;
    if (payload_size == 0x7F) {
      phosg::be_uint64_t wire_size;
      co_await this->r.read_data_into(&wire_size, sizeof(wire_size));
      payload_size = wire_size;
    } else if (payload_size == 0x7E) {
      phosg::be_uint16_t wire_size;
      co_await this->r.read_data_into(&wire_size, sizeof(wire_size));
      payload_size = wire_size;
    }

    if (payload_size > max_data_size) {
      throw std::runtime_error("Incoming WebSocket message exceeds size limit");
    }
    // If it's not a control message, check if adding the fragment to the previous message would cause the previous
    // message to exceed the length limit
    if (!(msg.opcode & 0x08) && prev_msg_present && (prev_msg.data.size() + payload_size > max_data_size)) {
      throw std::runtime_error("Incoming fragmented WebSocket message exceeds size limit");
    }

    // Read the masking key if present
    if (has_mask) {
      co_await this->r.read_data_into(msg.mask_key, sizeof(msg.mask_key));
    }

    // Read and unmask message data
    msg.data = co_await this->r.read_data(payload_size);
    if (has_mask) {
      for (size_t x = 0; x < msg.data.size(); x++) {
        msg.data[x] ^= msg.mask_key[x & 3];
      }
    }

    this->last_communication_time = phosg::now();

    // If the current message is a control message, respond appropriately (these can be sent in the middle of
    // fragmented messages)
    if (msg.opcode & 0x08) {
      if (msg.opcode == 0x0A) {
        // Ping response; ignore it

      } else if (msg.opcode == 0x08) {
        // Close message
        this->send_websocket_message(std::move(msg.data), msg.opcode);
        this->disconnect();

      } else if (msg.opcode == 0x09) {
        // Ping message
        this->send_websocket_message(std::move(msg.data), 0x0A);

      } else {
        // Unknown control message type
        this->disconnect();
      }
      continue;
    }

    // If there's an existing fragment, the current message's opcode should be zero; if there's no pending message, it
    // must not be zero
    if (prev_msg_present == (msg.opcode != 0)) {
      this->disconnect();
      continue;
    }

    // Save the message opcode, if present, and append the frame data
    if (!prev_msg_present) {
      prev_msg = std::move(msg);
    } else {
      prev_msg.header[0] = msg.header[0];
      prev_msg.header[1] = msg.header[1];
      if (msg.opcode) {
        prev_msg.opcode = msg.opcode;
      }
      if (has_mask) {
        prev_msg.mask_key[0] = msg.mask_key[0];
        prev_msg.mask_key[1] = msg.mask_key[1];
        prev_msg.mask_key[2] = msg.mask_key[2];
        prev_msg.mask_key[3] = msg.mask_key[3];
      }
      prev_msg.data += msg.data;
    }

    // If the FIN bit is set, then the frame is complete - append the payload to any pending payloads and call the
    // message handler. If the FIN bit isn't set, we need to receive at least one continuation frame to complete the
    // message.
    if (prev_msg.header[0] & 0x80) {
      co_return prev_msg;
    } else {
      prev_msg_present = true;
    }
  }

  throw std::runtime_error("WebSocket disconnected while waiting to receive");
}

std::string HTTPClient::generate_websocket_message_header(uint8_t opcode, size_t size) {
  phosg::StringWriter w;
  w.put_u8(0x80 | (opcode & 0x0F));
  if (size > 0xFFFF) {
    w.put_u8(0x7F);
    w.put_u64b(size);
  } else if (size > 0x7D) {
    w.put_u8(0x7E);
    w.put_u16b(size);
  } else {
    w.put_u8(size);
  }
  return std::move(w.str());
}

void HTTPClient::send_websocket_message(std::string&& data, uint8_t opcode) {
  this->outbound_data.emplace_back(this->generate_websocket_message_header(opcode, data.size()));
  this->outbound_data.emplace_back(std::move(data));
  this->send_buffer_nonempty_signal.set();
}

void HTTPClient::send_websocket_message(std::shared_ptr<const std::string> data, uint8_t opcode) {
  this->outbound_data.emplace_back(this->generate_websocket_message_header(opcode, data->size()));
  this->outbound_data.emplace_back(std::move(data));
  this->send_buffer_nonempty_signal.set();
}

void HTTPClient::enable_websockets() {
  this->is_websocket = true;
  asio::co_spawn(
      this->r.get_stream().get_executor(), HTTPClient::websocket_send_task(this->shared_from_this()), asio::detached);
}

void HTTPClient::disconnect() {
  if (this->is_websocket) {
    this->should_disconnect = true;
    this->send_buffer_nonempty_signal.set();
  } else {
    this->r.close();
  }
}

asio::awaitable<void> HTTPClient::websocket_send_task(std::shared_ptr<HTTPClient> client) {
  while (client->r.get_stream().is_open()) {
    std::deque<std::variant<std::string, std::shared_ptr<const std::string>>> to_send;
    to_send.swap(client->outbound_data);

    if (!to_send.empty()) {
      std::vector<asio::const_buffer> bufs;
      bufs.reserve(to_send.size());
      for (const auto& it : to_send) {
        if (std::holds_alternative<std::string>(it)) {
          const std::string& str = std::get<std::string>(it);
          bufs.emplace_back(asio::buffer(str.data(), str.size()));
        } else if (std::holds_alternative<std::shared_ptr<const std::string>>(it)) {
          const std::string* str = std::get<std::shared_ptr<const std::string>>(it).get();
          bufs.emplace_back(asio::buffer(str->data(), str->size()));
        }
      }
      co_await asio::async_write(client->r.get_stream(), bufs, asio::use_awaitable);
      to_send.clear();
    }

    if (client->outbound_data.empty()) {
      if (client->should_disconnect) {
        client->r.get_stream().close();
      } else {
        client->send_buffer_nonempty_signal.clear();
        co_await client->send_buffer_nonempty_signal.wait();
      }
    }
  }
}

const HTTPServerLimits DEFAULT_HTTP_LIMITS;
