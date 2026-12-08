#pragma once

#include <asio.hpp>
#include <asio/experimental/parallel_group.hpp>
#include <asio/experimental/promise.hpp>
#include <deque>
#include <exception>
#include <functional>
#include <optional>
#include <phosg/Strings.hh>

template <typename T>
class AsyncPromise {
public:
  AsyncPromise() = default;

  asio::awaitable<T> get() {
    if (!this->exc && !this->val.has_value()) {
      auto executor = co_await asio::this_coro::executor;
      co_await asio::async_initiate<decltype(asio::use_awaitable), void(std::error_code)>(
          [this, &executor](auto&& new_handler) {
            this->resolver_ref.emplace(ResolverRef{.resolve = std::move(new_handler), .executor = &executor});
          },
          asio::use_awaitable);
    }

    if (this->exc) {
      std::rethrow_exception(this->exc);
    } else if (this->val.has_value()) {
      co_return *this->val;
    } else {
      throw std::logic_error("AsyncPromise await resolved but did not have a value or exception");
    }
  }

  void set_value(T&& result) {
    if (this->done()) {
      throw std::logic_error("attempted to set value on completed promise");
    }
    this->val = result;
    this->resolve();
  }

  void set_exception(std::exception_ptr ex) {
    if (this->done()) {
      throw std::logic_error("attempted to set value on completed promise");
    }
    this->exc = ex;
    this->resolve();
  }

  void cancel() {
    this->set_exception(std::make_exception_ptr(std::runtime_error("AsyncPromise cancelled")));
  }

  bool done() const {
    return this->exc || this->val.has_value();
  }

private:
  struct ResolverRef {
    asio::detail::awaitable_handler<asio::any_io_executor, std::error_code> resolve;
    asio::any_io_executor* executor;
  };
  std::optional<T> val;
  std::exception_ptr exc;
  std::optional<ResolverRef> resolver_ref;

  void resolve() {
    if (this->resolver_ref) {
      auto* executor = this->resolver_ref->executor;
      ResolverRef ref = std::move(*this->resolver_ref);
      this->resolver_ref.reset();
      asio::post(*executor, [ref = std::move(ref)]() mutable -> void {
        ref.resolve(std::error_code{});
      });
    }
  }
};

template <>
class AsyncPromise<void> {
public:
  AsyncPromise() = default;

  asio::awaitable<void> get() {
    if (!this->exc && !this->returned) {
      auto executor = co_await asio::this_coro::executor;
      co_await asio::async_initiate<decltype(asio::use_awaitable), void(std::error_code)>(
          [this, &executor](auto&& new_handler) {
            this->resolver_ref.emplace(ResolverRef{.resolve = std::move(new_handler), .executor = &executor});
          },
          asio::use_awaitable);
    }

    if (this->exc) {
      std::rethrow_exception(this->exc);
    } else if (this->returned) {
      co_return;
    } else {
      throw std::logic_error("AsyncPromise await resolved but did not have a value or exception");
    }
  }

  void set_value() {
    if (this->done()) {
      throw std::logic_error("attempted to set value on completed promise");
    }
    this->returned = true;
    this->resolve();
  }

  void set_exception(std::exception_ptr ex) {
    if (this->done()) {
      throw std::logic_error("attempted to set value on completed promise");
    }
    this->exc = ex;
    this->resolve();
  }

  void cancel() {
    this->set_exception(std::make_exception_ptr(std::runtime_error("AsyncPromise cancelled")));
  }

  bool done() const {
    return this->exc || this->returned;
  }

private:
  struct ResolverRef {
    asio::detail::awaitable_handler<asio::any_io_executor, std::error_code> resolve;
    asio::any_io_executor* executor;
  };
  bool returned = false;
  std::exception_ptr exc;
  std::optional<ResolverRef> resolver_ref;

  void resolve() {
    if (this->resolver_ref) {
      auto* executor = this->resolver_ref->executor;
      ResolverRef ref = std::move(*this->resolver_ref);
      this->resolver_ref.reset();
      asio::post(*executor, [ref = std::move(ref)]() mutable -> void {
        ref.resolve(std::error_code{});
      });
    }
  }
};

class AsyncEvent {
public:
  AsyncEvent(asio::any_io_executor ex);
  AsyncEvent(const AsyncEvent&) = delete;
  AsyncEvent(AsyncEvent&&) = delete;
  AsyncEvent& operator=(const AsyncEvent&) = delete;
  AsyncEvent& operator=(AsyncEvent&&) = delete;

  void set();
  void clear();
  asio::awaitable<void> wait();

private:
  asio::any_io_executor executor;
  bool is_set;
  std::mutex lock;
  std::vector<std::unique_ptr<asio::detail::awaitable_handler<asio::any_io_executor>>> waiters;
};

template <typename StreamT>
class AsyncStreamReader {
public:
  explicit AsyncStreamReader(StreamT&& stream) : stream(std::move(stream)) {}
  AsyncStreamReader(const AsyncStreamReader&) = delete;
  AsyncStreamReader(AsyncStreamReader&&) = delete;
  AsyncStreamReader& operator=(const AsyncStreamReader&) = delete;
  AsyncStreamReader& operator=(AsyncStreamReader&&) = delete;
  ~AsyncStreamReader() = default;

  // Reads one line from the stream, buffering any extra data read. The delimiter is included in the returned line,
  // unless the stream ended (that is, EOF was received without ending the line). max_length = 0 means no maximum
  // length is enforced.
  asio::awaitable<std::string> read_line(const char* delimiter = "\n", size_t max_length = 0) {
    size_t delimiter_size = strlen(delimiter);
    if (delimiter_size == 0) {
      throw std::logic_error("delimiter is empty");
    }
    size_t delimiter_backup_bytes = delimiter_size - 1;

    size_t delimiter_pos = this->pending_data.find(delimiter);
    while ((delimiter_pos == std::string::npos) && (!max_length || (this->pending_data.size() < max_length))) {
      size_t pre_size = this->pending_data.size();
      this->pending_data.resize(max_length ? std::min(max_length, pre_size + 0x400) : (pre_size + 0x400));

      auto buf = asio::buffer(this->pending_data.data() + pre_size, this->pending_data.size() - pre_size);

      asio::error_code ec;
      size_t bytes_read = co_await this->stream.async_read_some(buf, asio::redirect_error(asio::use_awaitable, ec));
      if ((ec == asio::error::eof) || (ec == asio::error::operation_aborted)) {
        this->pending_data.resize(pre_size);
        co_return std::exchange(this->pending_data, {});
      } else if (ec) {
        throw std::system_error(ec);
      }

      this->pending_data.resize(pre_size + bytes_read);
      delimiter_pos = this->pending_data.find(
          delimiter, (delimiter_backup_bytes > pre_size) ? 0 : (pre_size - delimiter_backup_bytes));
    }

    if (delimiter_pos == std::string::npos) {
      throw std::runtime_error("line exceeds max length");
    }

    // TODO: It's not great that we copy the data here. There's probably a more idiomatic and efficient way to do this.
    std::string ret = this->pending_data.substr(0, delimiter_pos + delimiter_size);
    this->pending_data = this->pending_data.substr(delimiter_pos + delimiter_size);
    co_return ret;
  }

  asio::awaitable<std::string> read_data(size_t size) {
    std::string ret;
    if (this->pending_data.size() == size) {
      this->pending_data.swap(ret);
    } else if (this->pending_data.size() > size) {
      ret = this->pending_data.substr(0, size);
      this->pending_data = this->pending_data.substr(size);
    } else {
      size_t bytes_to_read = size - this->pending_data.size();
      this->pending_data.swap(ret);
      ret.resize(size);
      co_await asio::async_read(this->stream, asio::buffer(ret.data() + size - bytes_to_read, bytes_to_read), asio::use_awaitable);
    }
    co_return ret;
  }

  asio::awaitable<void> read_data_into(void* data, size_t size) {
    if (this->pending_data.size() == size) {
      memcpy(data, this->pending_data.data(), size);
      this->pending_data.clear();
    } else if (this->pending_data.size() > size) {
      memcpy(data, this->pending_data.data(), size);
      this->pending_data = this->pending_data.substr(size);
    } else {
      memcpy(data, this->pending_data.data(), this->pending_data.size());
      size_t bytes_to_read = size - this->pending_data.size();
      this->pending_data.clear();
      void* read_buf = reinterpret_cast<uint8_t*>(data) + size - bytes_to_read;
      co_await asio::async_read(this->stream, asio::buffer(read_buf, bytes_to_read), asio::use_awaitable);
    }
  }

  // The caller cannot know what the stream's read state is, so this should only be used when the caller intends to
  // write to the stream, not read
  inline StreamT& get_stream() {
    return this->stream;
  }

  inline bool is_open() const {
    return this->stream.is_open();
  }

  inline void close() {
    if (this->stream.is_open()) {
      this->stream.close();
    }
  }

private:
  std::string pending_data; // Data read but not yet returned to the caller
  StreamT stream;
};

asio::awaitable<void> async_sleep(std::chrono::steady_clock::duration duration);

inline asio::ip::tcp::endpoint make_endpoint_ipv4(uint32_t addr, uint16_t port) {
  return asio::ip::tcp::endpoint(asio::ip::address_v4(addr), port);
}

inline asio::ip::tcp::endpoint make_endpoint_ipv6(const void* addr, uint16_t port) {
  std::array<uint8_t, 0x10> bytes;
  for (size_t z = 0; z < 0x10; z++) {
    bytes[z] = reinterpret_cast<const uint8_t*>(addr)[z];
  }
  return asio::ip::tcp::endpoint(asio::ip::address_v6(bytes), port);
}

inline std::string str_for_endpoint(const asio::ip::tcp::endpoint& ep) {
  return ep.address().to_string() + std::format(":{}", ep.port());
}

inline uint32_t ipv4_addr_for_asio_addr(const asio::ip::address& addr) {
  if (!addr.is_v4()) {
    throw std::runtime_error("Address is not IPv4");
  }
  return addr.to_v4().to_uint();
}

asio::awaitable<asio::ip::tcp::socket> async_connect_tcp(uint32_t ipv4_addr, uint16_t port);
asio::awaitable<asio::ip::tcp::socket> async_connect_tcp(const std::string& host, uint16_t port);
asio::awaitable<asio::ip::tcp::socket> async_connect_tcp(const asio::ip::tcp::endpoint& ep);

template <typename FnT, typename... ArgTs>
asio::awaitable<std::invoke_result_t<FnT, ArgTs...>> call_on_thread_pool(asio::thread_pool& pool, FnT&& f, ArgTs&&... args) {
  using ReturnT = std::invoke_result_t<FnT, ArgTs...>;
  auto bound = std::bind(std::forward<FnT>(f), std::forward<ArgTs>(args)...);

  // We have to use a std::shared_ptr here in case call_on_thread_pool is canceled (in that case, the posted callback will
  // try to use promise after the call_on_thread_pool coroutine has been destroyed)
  auto promise = std::make_shared<AsyncPromise<ReturnT>>();
  asio::post(pool, [bound = std::move(bound), promise]() mutable {
    try {
      promise->set_value(bound());
    } catch (...) {
      promise->set_exception(std::current_exception());
    }
  });
  co_return co_await promise->get();
}
