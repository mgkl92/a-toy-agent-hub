#include "hub/http_server.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/json.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/errc.hpp>
#include <glog/logging.h>

#include "app_css.h"
#include "app_js.h"
#include "common/crypto.h"
#include "common/http.h"
#include "common/result.h"
#include "common/time.h"
#include "common/version.h"
#include "hub/config.h"
#include "hub/store.h"
#include "index_html.h"
#include "protocol/messages.h"

namespace agent_hub::hub {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
namespace websocket = beast::websocket;
namespace json = boost::json;

using tcp = asio::ip::tcp;
using ErrorCode = boost::system::error_code;
using Executor = asio::any_io_executor;

constexpr std::uint64_t kMaxHeaderBytes = 8 * 1024;
constexpr std::uint64_t kMaxBodyBytes = 256 * 1024;
constexpr auto kHttpIdleTimeout = std::chrono::seconds(30);
constexpr auto kTlsHandshakeTimeout = std::chrono::seconds(10);
constexpr std::int64_t kSessionTtlMs = 12LL * 60 * 60 * 1000;
constexpr std::size_t kMaxOutgoingFrames = 64;
constexpr int kDefaultEventLimit = 200;
constexpr int kMaxEventLimit = 500;
constexpr char kServerName[] = "agent-hub";
constexpr char kSessionCookieName[] = "agent_hub_session";

http::response<http::string_body> MakeJsonResponse(
    http::status status, const json::value& body,
    const http::request<http::string_body>& request) {
  return common::MakeJsonResponse(status, body, request, kServerName,
                                  request.keep_alive());
}

http::response<http::string_body> MakeErrorResponse(
    http::status status, std::string_view code, std::string_view message,
    const http::request<http::string_body>& request) {
  return common::MakeErrorResponse(status, code, message, request, kServerName,
                                   request.keep_alive());
}

http::response<http::string_body> MakeAssetResponse(
    std::string_view body, std::string_view content_type,
    const http::request<http::string_body>& request) {
  http::response<http::string_body> response{http::status::ok,
                                             request.version()};
  response.set(http::field::server, kServerName);
  response.set(http::field::content_type, content_type);
  response.set(http::field::cache_control, "no-store");
  response.body() = std::string(body);
  response.keep_alive(request.keep_alive());
  response.prepare_payload();
  return response;
}

// Parses a JSON object body. Never throws.
common::Result<json::object> ParseJsonObject(std::string_view text) {
  auto parsed = protocol::ParseJson(text);
  if (!parsed.ok()) {
    return common::Result<json::object>::Failure(parsed.error());
  }
  json::value value = std::move(parsed).TakeValue();
  if (!value.is_object()) {
    return common::Result<json::object>::Failure(
        "body must be a JSON object");
  }
  return common::Result<json::object>::Success(
      std::move(value.as_object()));
}

std::string ExtractCookie(const http::request<http::string_body>& request,
                          std::string_view name) {
  const auto it = request.find(http::field::cookie);
  if (it == request.end()) {
    return {};
  }
  std::string_view header = it->value();
  while (!header.empty()) {
    const std::size_t semicolon = header.find(';');
    std::string_view part = header.substr(0, semicolon);
    while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) {
      part.remove_prefix(1);
    }
    if (part.size() > name.size() &&
        part.substr(0, name.size()) == name && part[name.size()] == '=') {
      return std::string(part.substr(name.size() + 1));
    }
    if (semicolon == std::string_view::npos) {
      break;
    }
    header.remove_prefix(semicolon + 1);
  }
  return {};
}

int HexValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

std::string UrlDecode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '+') {
      out.push_back(' ');
      continue;
    }
    if (c == '%' && i + 2 < text.size()) {
      const int high = HexValue(text[i + 1]);
      const int low = HexValue(text[i + 2]);
      if (high >= 0 && low >= 0) {
        out.push_back(static_cast<char>((high << 4) | low));
        i += 2;
        continue;
      }
    }
    out.push_back(c);
  }
  return out;
}

struct QueryParams {
  int limit = kDefaultEventLimit;
  std::string machine_id;
  std::string session_id;
  std::int64_t task_id = 0;
  std::string q;
};

common::Result<QueryParams> ParseQueryParams(std::string_view query) {
  QueryParams params;
  std::size_t pos = 0;
  while (pos < query.size()) {
    const std::size_t amp = query.find('&', pos);
    const std::string_view part =
        query.substr(pos, amp == std::string_view::npos
                              ? std::string_view::npos
                              : amp - pos);
    pos = amp == std::string_view::npos ? query.size() : amp + 1;
    if (part.empty()) {
      continue;
    }
    const std::size_t equals = part.find('=');
    const std::string key = UrlDecode(part.substr(0, equals));
    const std::string value =
        equals == std::string_view::npos
            ? std::string()
            : UrlDecode(part.substr(equals + 1));
    if (key == "limit") {
      int parsed = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec != std::errc() || ptr != value.data() + value.size() ||
          parsed < 1) {
        return common::Result<QueryParams>::Failure("invalid limit");
      }
      params.limit = std::min(parsed, kMaxEventLimit);
    } else if (key == "task_id") {
      std::int64_t parsed = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec != std::errc() || ptr != value.data() + value.size() ||
          parsed < 1) {
        return common::Result<QueryParams>::Failure("invalid task_id");
      }
      params.task_id = parsed;
    } else if (key == "machine_id") {
      params.machine_id = value;
    } else if (key == "session_id") {
      params.session_id = value;
    } else if (key == "q") {
      params.q = value;
    }
  }
  return common::Result<QueryParams>::Success(std::move(params));
}

// In-memory browser sessions for the single operator identity. Restarting the
// hub invalidates browser logins; that is intentional for this "toy" scope.
class CookieSessions {
 public:
  std::string Create() {
    std::string token = common::RandomHex(32);
    if (token.empty()) {
      return {};
    }
    const std::int64_t expiry_ms = common::NowMillis() + kSessionTtlMs;
    std::lock_guard<std::mutex> lock(mutex_);
    PurgeExpiredLocked(common::NowMillis());
    sessions_[token] = expiry_ms;
    return token;
  }

  bool Validate(std::string_view token) {
    if (token.empty()) {
      return false;
    }
    const std::int64_t now_ms = common::NowMillis();
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(std::string(token));
    if (it == sessions_.end()) {
      return false;
    }
    if (it->second <= now_ms) {
      sessions_.erase(it);
      return false;
    }
    return true;
  }

 private:
  void PurgeExpiredLocked(std::int64_t now_ms) {
    for (auto it = sessions_.begin(); it != sessions_.end();) {
      if (it->second <= now_ms) {
        it = sessions_.erase(it);
      } else {
        ++it;
      }
    }
  }

  std::mutex mutex_;
  std::unordered_map<std::string, std::int64_t> sessions_;
};

struct Subscriber {
  std::function<void(const std::string&)> deliver;
};

// Fans WebUI notifications out to authenticated browser connections. Holds
// only weak references so a closed tab is collected on the next broadcast.
class Broadcaster {
 public:
  void Subscribe(const std::shared_ptr<Subscriber>& subscriber) {
    std::lock_guard<std::mutex> lock(mutex_);
    subscribers_.push_back(subscriber);
  }

  void Broadcast(const std::string& frame) {
    std::vector<std::shared_ptr<Subscriber>> live;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = subscribers_.begin();
      while (it != subscribers_.end()) {
        if (auto subscriber = it->lock()) {
          live.push_back(std::move(subscriber));
          ++it;
        } else {
          it = subscribers_.erase(it);
        }
      }
    }
    for (const auto& subscriber : live) {
      if (subscriber->deliver) {
        subscriber->deliver(frame);
      }
    }
  }

 private:
  std::mutex mutex_;
  std::vector<std::weak_ptr<Subscriber>> subscribers_;
};

// Type-erased WebSocket layer so plain and TLS connections share the
// same lifecycle code.
class WsStream {
 public:
  virtual ~WsStream() = default;

  virtual asio::awaitable<ErrorCode> Accept(
      const http::request<http::string_body>& request) = 0;
  virtual asio::awaitable<std::tuple<ErrorCode, std::size_t>> AsyncRead(
      beast::flat_buffer& buffer) = 0;
  virtual asio::awaitable<std::tuple<ErrorCode, std::size_t>> AsyncWrite(
      asio::const_buffer buffer) = 0;
  virtual bool GotText() const = 0;
  virtual tcp::socket& LowestSocket() = 0;
};

template <typename Layer>
class WsStreamImpl final : public WsStream {
 public:
  explicit WsStreamImpl(websocket::stream<Layer> ws)
      : ws_(std::move(ws)) {}

  asio::awaitable<ErrorCode> Accept(
      const http::request<http::string_body>& request) override {
    ws_.set_option(
        websocket::stream_base::timeout::suggested(beast::role_type::server));
    auto [ec] = co_await ws_.async_accept(
        request, asio::as_tuple(asio::use_awaitable));
    if (!ec) {
      ws_.text(true);
      beast::get_lowest_layer(ws_.next_layer()).expires_never();
    }
    co_return ec;
  }

  asio::awaitable<std::tuple<ErrorCode, std::size_t>> AsyncRead(
      beast::flat_buffer& buffer) override {
    auto [ec, bytes] = co_await ws_.async_read(
        buffer, asio::as_tuple(asio::use_awaitable));
    co_return std::make_tuple(ec, bytes);
  }

  asio::awaitable<std::tuple<ErrorCode, std::size_t>> AsyncWrite(
      asio::const_buffer buffer) override {
    auto [ec, bytes] = co_await ws_.async_write(
        buffer, asio::as_tuple(asio::use_awaitable));
    co_return std::make_tuple(ec, bytes);
  }

  bool GotText() const override { return ws_.got_text(); }

  tcp::socket& LowestSocket() override {
    return beast::get_lowest_layer(ws_.next_layer()).socket();
  }

 private:
  websocket::stream<Layer> ws_;
};

// Shared lifecycle for worker and browser WebSocket connections: outbound
// queue bounded by kMaxOutgoingFrames, wake timer, sender pump, receiver loop
// and idempotent close. All state is touched only on `executor`.
class WsConnectionBase : public std::enable_shared_from_this<WsConnectionBase> {
 public:
  WsConnectionBase(std::shared_ptr<WsStream> ws_in, Executor ex)
      : ws(std::move(ws_in)), executor(std::move(ex)), wake(executor) {}
  virtual ~WsConnectionBase() = default;

  // Must run on `executor`.
  void PushFrame(std::string frame) {
    if (closing) {
      return;
    }
    if (outgoing.size() >= kMaxOutgoingFrames) {
      Shutdown();
      return;
    }
    outgoing.push_back(std::move(frame));
    wake.cancel();
  }

  // Must run on `executor`. Lets already queued frames flush, then closes.
  void RequestCloseAfterFlush() {
    if (closing) {
      return;
    }
    closing = true;
    wake.cancel();
  }

  // Must run on `executor`. Cancels timers, drops queued frames and closes the
  // socket immediately.
  void Shutdown() {
    closing = true;
    outgoing.clear();
    wake.cancel();
    CloseSocket();
  }

  void CloseFromReceiver() { Shutdown(); }

  // Must run on `executor`.
  void CloseSocket() {
    if (ws == nullptr) {
      return;
    }
    ErrorCode ec;
    tcp::socket& socket = ws->LowestSocket();
    socket.shutdown(tcp::socket::shutdown_send, ec);
    socket.close(ec);
  }

  asio::awaitable<void> SenderLoop() {
    auto self = shared_from_this();
    for (;;) {
      if (!self->outgoing.empty()) {
        std::string frame = std::move(self->outgoing.front());
        self->outgoing.pop_front();
        auto [ec, bytes] = co_await self->ws->AsyncWrite(
            asio::buffer(frame));
        (void)bytes;
        if (ec) {
          break;
        }
        continue;
      }
      if (self->closing) {
        break;
      }
      self->wake.expires_at(std::chrono::steady_clock::time_point::max());
      auto [ec] =
          co_await self->wake.async_wait(asio::as_tuple(asio::use_awaitable));
      if (ec && ec != asio::error::operation_aborted) {
        break;
      }
    }
    self->CloseFromReceiver();
  }

  asio::awaitable<void> ReceiverLoop() {
    auto self = shared_from_this();
    beast::flat_buffer buffer;
    for (;;) {
      auto [ec, bytes] = co_await self->ws->AsyncRead(buffer);
      (void)bytes;
      if (ec) {
        break;
      }
      const bool is_text = self->ws->GotText();
      std::string text = beast::buffers_to_string(buffer.data());
      buffer.consume(buffer.size());
      self->HandleIncoming(text, is_text);
    }
    self->CloseFromReceiver();
  }

  std::shared_ptr<WsStream> ws;
  Executor executor;
  bool closing = false;
  std::deque<std::string> outgoing;
  asio::steady_timer wake;

 protected:
  virtual void HandleIncoming(std::string_view /*text*/, bool /*is_text*/) {}
};

// One worker WebSocket connection. Store completions hop back to `executor`.
struct WorkerConnection : public WsConnectionBase {
  Store* store;
  std::shared_ptr<Broadcaster> broadcaster;
  std::string machine_id;
  common::Sha256Digest token_hash;
  bool registered = false;

  WorkerConnection(std::shared_ptr<WsStream> ws_in, Executor ex,
                   Store* store_in,
                   std::shared_ptr<Broadcaster> broadcaster_in,
                   std::string machine_id_in,
                   common::Sha256Digest token_hash_in)
      : WsConnectionBase(std::move(ws_in), std::move(ex)),
        store(store_in),
        broadcaster(std::move(broadcaster_in)),
        machine_id(std::move(machine_id_in)),
        token_hash(std::move(token_hash_in)) {}

  void SendError(std::string_view code, std::string_view message,
                 std::string_view correlation_id = {}) {
    LOG(WARNING) << "worker protocol error: machine_id=" << machine_id
                 << " code=" << code << " message=" << message;
    PushFrame(protocol::BuildError(code, message, correlation_id));
  }

  void HandleIncoming(std::string_view text, bool is_text) override {
    if (!is_text) {
      SendError("binary_not_supported", "worker frames must be text");
      return;
    }
    HandleFrame(text);
  }

  void HandleFrame(std::string_view text) {
    auto parsed = protocol::ParseJson(text);
    if (!parsed.ok()) {
      SendError("bad_json", parsed.error());
      return;
    }
    json::value value = std::move(parsed).TakeValue();
    auto type_result = protocol::GetMessageType(value);
    if (!type_result.ok()) {
      SendError("invalid_message", type_result.error());
      return;
    }
    const json::object& object = value.as_object();
    auto correlation_result = protocol::GetCorrelationId(object);
    if (!correlation_result.ok()) {
      SendError("invalid_correlation_id", correlation_result.error());
      return;
    }
    const std::string_view type = type_result.value();
    const std::string& correlation_id = correlation_result.value();
    if (type == protocol::message_type::kHello) {
      HandleHello(object, correlation_id);
    } else if (type == protocol::message_type::kHeartbeat) {
      HandleHeartbeat(object, correlation_id);
    } else if (type == protocol::message_type::kEvents) {
      HandleEvents(object, correlation_id);
    } else if (type == protocol::message_type::kError) {
      HandleWorkerError(object, correlation_id);
    } else {
      SendError("unknown_type",
                "unsupported message type: " + std::string(type),
                correlation_id);
    }
  }

  void HandleHello(const json::object& object,
                   std::string_view correlation_id) {
    if (registered) {
      SendError("unexpected_message", "hello already received",
                correlation_id);
      return;
    }
    auto parsed = protocol::ParseHello(object);
    if (!parsed.ok()) {
      SendError("invalid_hello", parsed.error(), correlation_id);
      return;
    }
    protocol::Hello hello = std::move(parsed).TakeValue();
    if (hello.protocol_version != protocol::kProtocolVersion) {
      SendError("unsupported_version",
                "hub requires protocol version " +
                    std::to_string(protocol::kProtocolVersion),
                correlation_id);
      RequestCloseAfterFlush();
      return;
    }
    if (hello.machine_id != machine_id) {
      SendError("machine_mismatch",
                "hello machine_id does not match the token", correlation_id);
      RequestCloseAfterFlush();
      return;
    }
    registered = true;
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->UpsertMachine(
        hello, token_hash,
        [self, hello, correlation = std::move(correlation)](ErrorCode ec) {
          asio::post(self->executor, [self, ec, hello,
                                      correlation]() {
            if (ec) {
              if (ec == boost::system::errc::make_error_code(
                            boost::system::errc::permission_denied)) {
                self->SendError("machine_revoked",
                                "machine token has been revoked",
                                correlation);
                self->RequestCloseAfterFlush();
              } else {
                self->SendError("store_error", "failed to register machine",
                                correlation);
              }
              return;
            }
            self->PushFrame(
                protocol::BuildWelcome(self->machine_id, correlation));
            if (self->broadcaster != nullptr) {
              self->broadcaster->Broadcast(
                  protocol::BuildMachineNotification(self->machine_id));
            }
          });
        });
  }

  void HandleWorkerError(const json::object& object,
                         std::string_view correlation_id) {
    auto error = protocol::ParseError(object);
    if (!error.ok()) {
      SendError("invalid_message", error.error(), correlation_id);
      return;
    }
    LOG(WARNING) << "worker reported error: machine_id=" << machine_id
                 << " code=" << error.value().code
                 << " message=" << error.value().message;
    if (!registered) {
      RequestCloseAfterFlush();
    }
  }

  void HandleHeartbeat(const json::object& /*object*/,
                       std::string_view correlation_id) {
    if (!registered) {
      SendError("not_registered", "hello required before heartbeat",
                correlation_id);
      return;
    }
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->TouchMachine(
        machine_id, common::NowMillis(),
        [self, correlation = std::move(correlation)](ErrorCode ec) {
          if (!ec) {
            return;
          }
          asio::post(self->executor, [self, correlation]() {
            self->SendError("store_error", "failed to record heartbeat",
                            correlation);
          });
        });
  }

  void HandleEvents(const json::object& object,
                    std::string_view correlation_id) {
    if (!registered) {
      SendError("not_registered", "hello required before events",
                correlation_id);
      return;
    }
    auto parsed = protocol::ParseEventBatch(object);
    if (!parsed.ok()) {
      SendError("invalid_events", parsed.error(), correlation_id);
      return;
    }
    protocol::EventBatch batch = std::move(parsed).TakeValue();
    if (batch.events.empty()) {
      return;
    }
    auto self = std::static_pointer_cast<WorkerConnection>(shared_from_this());
    std::string correlation(correlation_id);
    store->RecordEventBatch(
        machine_id, std::move(batch.events),
        [self, correlation = std::move(correlation)](
            ErrorCode ec, EventBatchResult result) {
          asio::post(
              self->executor,
              [self, ec, result = std::move(result),
               correlation]() mutable {
                if (ec) {
                  self->SendError("store_error", "failed to record events",
                                  correlation);
                  return;
                }
                for (const CursorAck& ack : result.acks) {
                  self->PushFrame(protocol::BuildCursorAck(
                      ack.session_id, ack.acked_seq, correlation));
                }
                if (self->broadcaster != nullptr) {
                  for (const AcceptedEvent& accepted : result.accepted) {
                    self->broadcaster->Broadcast(
                        protocol::BuildEventNotification(
                            self->machine_id, accepted.id, accepted.session_id,
                            accepted.seq, accepted.event_type,
                            accepted.payload, accepted.received_at_ms));
                  }
                }
              });
        });
  }
};

// One authenticated browser WebSocket connection. Incoming browser frames are
// consumed and ignored; outgoing frames share the bounded queue above.
struct UiConnection : public WsConnectionBase {
  std::shared_ptr<Subscriber> subscriber;

  UiConnection(std::shared_ptr<WsStream> ws_in, Executor ex)
      : WsConnectionBase(std::move(ws_in), std::move(ex)) {}
};

// Awaits a Store completion (which is posted from the io_context to the
// connection executor) on an Asio timer without blocking the io_context.
template <typename T>
struct AsyncWaiter {
  common::Result<T> result;
  bool ready = false;
  asio::steady_timer timer;

  explicit AsyncWaiter(const Executor& executor) : timer(executor) {}
};

template <typename T, typename StartFn>
asio::awaitable<common::Result<T>> RunAsync(const Executor& executor,
                                            StartFn start) {
  auto waiter = std::make_shared<AsyncWaiter<T>>(executor);
  std::function<void(common::Result<T>)> complete =
      [waiter, executor](common::Result<T> result) {
        asio::post(executor,
                   [waiter, result = std::move(result)]() mutable {
                     waiter->result = std::move(result);
                     waiter->ready = true;
                     waiter->timer.cancel();
                   });
      };
  start(std::move(complete));
  waiter->timer.expires_at(std::chrono::steady_clock::time_point::max());
  co_await waiter->timer.async_wait(asio::as_tuple(asio::use_awaitable));
  if (!waiter->ready) {
    co_return common::Result<T>::Failure("operation cancelled");
  }
  co_return std::move(waiter->result);
}

bool IsAllowedBindAddress(const asio::ip::address& address) {
  if (address.is_loopback()) {
    return true;
  }
  if (address.is_v4()) {
    // Tailscale IPv4 addresses live in 100.64.0.0/10 (CGNAT space).
    const auto bytes = address.to_v4().to_bytes();
    return bytes[0] == 100 && (bytes[1] & 0xC0) == 64;
  }
  if (address.is_v6()) {
    // Tailscale IPv6 addresses live in fd7a:115c:a1e0::/48.
    const auto bytes = address.to_v6().to_bytes();
    return bytes[0] == 0xfd && bytes[1] == 0x7a && bytes[2] == 0x11 &&
           bytes[3] == 0x5c && bytes[4] == 0xa1 && bytes[5] == 0xe0;
  }
  return false;
}

// Tracks live HTTP and WebSocket connections so shutdown can cancel every
// socket and wait for connection handlers to unwind. Each registration is
// owned by the connection handler coroutine; the registry keeps weak refs.
struct ConnectionRegistration {
  Executor executor;
  std::function<void()> cancel;
};

class ConnectionRegistry {
 public:
  std::shared_ptr<ConnectionRegistration> Add(Executor executor,
                                              std::function<void()> cancel) {
    auto registration = std::make_shared<ConnectionRegistration>(
        ConnectionRegistration{std::move(executor), std::move(cancel)});
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.push_back(registration);
    return registration;
  }

  void ShutdownAll() {
    std::vector<std::shared_ptr<ConnectionRegistration>> live;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = entries_.begin();
      while (it != entries_.end()) {
        if (auto registration = it->lock()) {
          live.push_back(std::move(registration));
          ++it;
        } else {
          it = entries_.erase(it);
        }
      }
    }
    for (const auto& registration : live) {
      asio::post(registration->executor, [registration]() {
        if (registration->cancel) {
          registration->cancel();
        }
      });
    }
  }

  std::size_t ActiveCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t count = 0;
    for (const auto& entry : entries_) {
      if (!entry.expired()) {
        ++count;
      }
    }
    return count;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<std::weak_ptr<ConnectionRegistration>> entries_;
};

struct SnapshotRoute {
  std::string_view path;
  void (*start)(Store* store, std::int64_t now_ms, const QueryParams& params,
                Store::SnapshotCompletion complete);
};

void StartSnapshotMachines(Store* store, std::int64_t now_ms,
                           const QueryParams& /*params*/,
                           Store::SnapshotCompletion complete) {
  store->SnapshotMachinesAsync(now_ms, std::move(complete));
}

void StartSnapshotSessions(Store* store, std::int64_t /*now_ms*/,
                           const QueryParams& /*params*/,
                           Store::SnapshotCompletion complete) {
  store->SnapshotSessionsAsync(std::move(complete));
}

void StartSnapshotEvents(Store* store, std::int64_t /*now_ms*/,
                         const QueryParams& params,
                         Store::SnapshotCompletion complete) {
  EventQuery query;
  query.limit = params.limit;
  query.machine_id = params.machine_id;
  query.session_id = params.session_id;
  query.task_id = params.task_id;
  query.search = params.q;
  store->SnapshotEventsAsync(std::move(query), std::move(complete));
}

void StartSnapshotTasks(Store* store, std::int64_t /*now_ms*/,
                        const QueryParams& /*params*/,
                        Store::SnapshotCompletion complete) {
  store->SnapshotTasksAsync(std::move(complete));
}

void StartSnapshotLeases(Store* store, std::int64_t /*now_ms*/,
                         const QueryParams& /*params*/,
                         Store::SnapshotCompletion complete) {
  store->SnapshotLeasesAsync(std::move(complete));
}

void StartSnapshotGates(Store* store, std::int64_t /*now_ms*/,
                        const QueryParams& /*params*/,
                        Store::SnapshotCompletion complete) {
  store->SnapshotGatesAsync(std::move(complete));
}

void StartSnapshotCheckpoints(Store* store, std::int64_t /*now_ms*/,
                              const QueryParams& /*params*/,
                              Store::SnapshotCompletion complete) {
  store->SnapshotCheckpointsAsync(std::move(complete));
}

constexpr SnapshotRoute kSnapshotRoutes[] = {
    {"/api/machines", &StartSnapshotMachines},
    {"/api/sessions", &StartSnapshotSessions},
    {"/api/events", &StartSnapshotEvents},
    {"/api/tasks", &StartSnapshotTasks},
    {"/api/leases", &StartSnapshotLeases},
    {"/api/gates", &StartSnapshotGates},
    {"/api/checkpoints", &StartSnapshotCheckpoints},
};

const SnapshotRoute* FindSnapshotRoute(std::string_view path) {
  for (const SnapshotRoute& route : kSnapshotRoutes) {
    if (route.path == path) {
      return &route;
    }
  }
  return nullptr;
}

asio::awaitable<common::Result<boost::json::value>> RunSnapshot(
    const Executor& executor, Store* store, const SnapshotRoute& route,
    std::int64_t now_ms, QueryParams params) {
  co_return co_await RunAsync<boost::json::value>(
      executor,
      [store, route = &route, now_ms, params = std::move(params)](
          Store::SnapshotCompletion complete) mutable {
        route->start(store, now_ms, params, std::move(complete));
      });
}

}  // namespace

class HttpServer::Impl {
 public:
  Impl(asio::io_context& io, HubConfig config, Store* store)
      : io_(io),
        config_(std::move(config)),
        store_(store),
        broadcaster_(std::make_shared<Broadcaster>()) {}

  bool Start(std::string* error);
  void Stop();
  std::size_t ActiveConnections() const { return connections_.ActiveCount(); }

 private:
  asio::awaitable<void> AcceptLoop(std::shared_ptr<tcp::acceptor> acceptor);
  template <typename Layer>
  asio::awaitable<void> ServeHttp(
      std::shared_ptr<Layer> stream,
      std::shared_ptr<ConnectionRegistration> registration);
  asio::awaitable<void> HandlePlainConnection(
      std::shared_ptr<beast::tcp_stream> stream);
  asio::awaitable<void> HandleTlsConnection(
      std::shared_ptr<ssl::stream<beast::tcp_stream>> stream);
  template <typename Layer>
  asio::awaitable<void> HandleUpgrade(std::shared_ptr<Layer> stream,
                                      http::request<http::string_body> request);
  template <typename Stream>
  asio::awaitable<void> RejectUpgrade(
      Stream& stream, const http::request<http::string_body>& request,
      http::status status, std::string_view code, std::string_view message);

  asio::awaitable<http::response<http::string_body>> RouteHttp(
      const http::request<http::string_body>& request);
  http::response<http::string_body> HandleLogin(
      const http::request<http::string_body>& request);
  asio::awaitable<http::response<http::string_body>> HandleRevokeMachine(
      std::string machine_id,
      const http::request<http::string_body>& request);
  bool IsOperatorAuthorized(
      const http::request<http::string_body>& request);
  bool FindWorkerCredential(std::string_view token,
                            WorkerCredential* credential);
  void RegisterWorker(const std::shared_ptr<WorkerConnection>& worker);
  void DisconnectRevokedWorkers(const std::string& machine_id);

  asio::io_context& io_;
  HubConfig config_;
  Store* store_;
  std::shared_ptr<Broadcaster> broadcaster_;
  CookieSessions cookie_sessions_;
  std::shared_ptr<tcp::acceptor> acceptor_;
  std::shared_ptr<ssl::context> ssl_context_;
  ConnectionRegistry connections_;
  std::mutex workers_mutex_;
  std::vector<std::weak_ptr<WorkerConnection>> workers_;
};

bool HttpServer::Impl::Start(std::string* error) {
  ErrorCode ec;
  const asio::ip::address address =
      asio::ip::make_address(config_.bind_address, ec);
  if (ec) {
    if (error != nullptr) {
      *error = "invalid bind address: " + ec.message();
    }
    return false;
  }
  if (!IsAllowedBindAddress(address)) {
    if (error != nullptr) {
      *error = "refusing to bind to " + config_.bind_address +
               ": only loopback and Tailscale addresses are allowed";
    }
    return false;
  }
  if (!config_.tls_cert_path.empty()) {
    auto context = std::make_shared<ssl::context>(ssl::context::tls_server);
    context->set_options(ssl::context::default_workarounds |
                             ssl::context::no_sslv2 |
                             ssl::context::no_sslv3 |
                             ssl::context::no_tlsv1 |
                             ssl::context::no_tlsv1_1 |
                             ssl::context::single_dh_use,
                         ec);
    if (!ec) {
      context->use_certificate_chain_file(config_.tls_cert_path, ec);
    }
    if (!ec) {
      context->use_private_key_file(config_.tls_key_path,
                                    ssl::context::pem, ec);
    }
    if (ec) {
      if (error != nullptr) {
        *error = "failed to configure TLS: " + ec.message();
      }
      return false;
    }
    ssl_context_ = std::move(context);
  }
  const tcp::endpoint endpoint(address, config_.port);
  auto acceptor = std::make_shared<tcp::acceptor>(io_);
  acceptor->open(endpoint.protocol(), ec);
  if (!ec) {
    acceptor->set_option(asio::socket_base::reuse_address(true), ec);
  }
  if (!ec) {
    acceptor->bind(endpoint, ec);
  }
  if (!ec) {
    acceptor->listen(asio::socket_base::max_listen_connections, ec);
  }
  if (ec) {
    if (error != nullptr) {
      *error = "failed to listen on " + config_.bind_address + ":" +
               std::to_string(config_.port) + ": " + ec.message();
    }
    acceptor->close();
    return false;
  }
  acceptor_ = acceptor;
  asio::co_spawn(io_, AcceptLoop(acceptor), asio::detached);
  return true;
}

void HttpServer::Impl::Stop() {
  if (acceptor_ != nullptr) {
    ErrorCode ec;
    acceptor_->close(ec);
  }
  connections_.ShutdownAll();
}

asio::awaitable<void> HttpServer::Impl::AcceptLoop(
    std::shared_ptr<tcp::acceptor> acceptor) {
  for (;;) {
    auto [ec, socket] =
        co_await acceptor->async_accept(asio::as_tuple(asio::use_awaitable));
    if (ec) {
      if (ec == asio::error::operation_aborted ||
          ec == asio::error::bad_descriptor) {
        co_return;
      }
      LOG(WARNING) << "accept failed: " << ec.message();
      continue;
    }
    asio::strand<asio::io_context::executor_type> strand =
        asio::make_strand(io_.get_executor());
    if (ssl_context_ != nullptr) {
      auto stream = std::make_shared<ssl::stream<beast::tcp_stream>>(
          beast::tcp_stream(std::move(socket)), *ssl_context_);
      asio::co_spawn(strand, HandleTlsConnection(std::move(stream)),
                     asio::detached);
    } else {
      auto stream = std::make_shared<beast::tcp_stream>(std::move(socket));
      asio::co_spawn(strand, HandlePlainConnection(std::move(stream)),
                     asio::detached);
    }
  }
}

template <typename Layer>
asio::awaitable<void> HttpServer::Impl::ServeHttp(
    std::shared_ptr<Layer> stream,
    std::shared_ptr<ConnectionRegistration> registration) {
  (void)registration;
  beast::flat_buffer buffer;
  for (;;) {
    http::request_parser<http::string_body> parser;
    parser.body_limit(kMaxBodyBytes);
    parser.header_limit(kMaxHeaderBytes);
    beast::get_lowest_layer(*stream).expires_after(kHttpIdleTimeout);
    auto [ec, bytes] = co_await http::async_read(
        *stream, buffer, parser, asio::as_tuple(asio::use_awaitable));
    (void)bytes;
    if (ec) {
      co_return;
    }
    http::request<http::string_body> request = parser.release();
    if (websocket::is_upgrade(request)) {
      co_await HandleUpgrade(stream, std::move(request));
      co_return;
    }
    http::response<http::string_body> response = co_await RouteHttp(request);
    const bool keep_alive = response.keep_alive();
    beast::get_lowest_layer(*stream).expires_after(kHttpIdleTimeout);
    auto [write_ec, written] = co_await http::async_write(
        *stream, response, asio::as_tuple(asio::use_awaitable));
    (void)written;
    if (write_ec || !keep_alive) {
      co_return;
    }
  }
}

asio::awaitable<void> HttpServer::Impl::HandlePlainConnection(
    std::shared_ptr<beast::tcp_stream> stream) {
  const Executor executor = co_await asio::this_coro::executor;
  auto registration = connections_.Add(
      executor, [weak = std::weak_ptr<beast::tcp_stream>(stream)]() {
        if (auto locked = weak.lock()) {
          ErrorCode ec;
          beast::get_lowest_layer(*locked).socket().close(ec);
        }
      });
  co_await ServeHttp(std::move(stream), std::move(registration));
}

asio::awaitable<void> HttpServer::Impl::HandleTlsConnection(
    std::shared_ptr<ssl::stream<beast::tcp_stream>> stream) {
  const Executor executor = co_await asio::this_coro::executor;
  auto registration = connections_.Add(
      executor,
      [weak = std::weak_ptr<ssl::stream<beast::tcp_stream>>(stream)]() {
        if (auto locked = weak.lock()) {
          ErrorCode ec;
          beast::get_lowest_layer(*locked).socket().close(ec);
        }
      });
  beast::get_lowest_layer(*stream).expires_after(kTlsHandshakeTimeout);
  auto [ec] = co_await stream->async_handshake(
      ssl::stream_base::server, asio::as_tuple(asio::use_awaitable));
  if (ec) {
    LOG(WARNING) << "TLS handshake failed: " << ec.message();
    ErrorCode close_ec;
    beast::get_lowest_layer(*stream).socket().close(close_ec);
    co_return;
  }
  beast::get_lowest_layer(*stream).expires_never();
  co_await ServeHttp(std::move(stream), std::move(registration));
}

template <typename Stream>
asio::awaitable<void> HttpServer::Impl::RejectUpgrade(
    Stream& stream, const http::request<http::string_body>& request,
    http::status status, std::string_view code, std::string_view message) {
  http::response<http::string_body> response =
      MakeErrorResponse(status, code, message, request);
  response.keep_alive(false);
  response.set(http::field::connection, "close");
  beast::get_lowest_layer(stream).expires_after(kHttpIdleTimeout);
  co_await http::async_write(stream, response,
                             asio::as_tuple(asio::use_awaitable));
}

template <typename Layer>
asio::awaitable<void> HttpServer::Impl::HandleUpgrade(
    std::shared_ptr<Layer> stream,
    http::request<http::string_body> request) {
  std::string_view target = request.target();
  const std::size_t query_pos = target.find('?');
  if (query_pos != std::string_view::npos) {
    target = target.substr(0, query_pos);
  }
  const Executor executor = co_await asio::this_coro::executor;

  if (target == "/ws/worker") {
    WorkerCredential credential;
    if (!FindWorkerCredential(common::ExtractBearerToken(request),
                              &credential)) {
      co_await RejectUpgrade(*stream, request, http::status::unauthorized,
                             "unauthorized",
                             "valid worker bearer token required");
      co_return;
    }
    auto revoked = co_await RunAsync<bool>(
        executor,
        [this, machine_id = credential.machine_id,
         token_hash = credential.token_hash](Store::BoolCompletion complete) {
          store_->IsMachineRevokedAsync(machine_id, token_hash,
                                        std::move(complete));
        });
    if (!revoked.ok()) {
      co_await RejectUpgrade(*stream, request,
                             http::status::internal_server_error,
                             "store_error", "failed to check revocation");
      co_return;
    }
    if (revoked.value()) {
      co_await RejectUpgrade(*stream, request, http::status::unauthorized,
                             "token_revoked",
                             "worker token has been revoked");
      co_return;
    }
    auto ws = std::make_shared<WsStreamImpl<Layer>>(
        websocket::stream<Layer>(std::move(*stream)));
    stream.reset();
    auto upgrade_registration = connections_.Add(
        executor, [weak = std::weak_ptr<WsStream>(ws)]() {
          if (auto locked = weak.lock()) {
            ErrorCode ec;
            locked->LowestSocket().close(ec);
          }
        });
    ErrorCode accept_ec = co_await ws->Accept(request);
    if (accept_ec) {
      co_return;
    }
    auto connection = std::make_shared<WorkerConnection>(
        std::move(ws), executor, store_, broadcaster_, credential.machine_id,
        credential.token_hash);
    auto registration = connections_.Add(
        executor,
        [weak = std::weak_ptr<WsConnectionBase>(connection)]() {
          if (auto locked = weak.lock()) {
            locked->Shutdown();
          }
        });
    upgrade_registration.reset();
    RegisterWorker(connection);
    (void)registration;
    LOG(INFO) << "worker connected: machine_id=" << credential.machine_id;
    asio::co_spawn(executor, connection->SenderLoop(), asio::detached);
    co_await connection->ReceiverLoop();
    LOG(INFO) << "worker disconnected: machine_id=" << credential.machine_id;
    co_return;
  }

  if (target == "/ws/ui") {
    if (!cookie_sessions_.Validate(
            ExtractCookie(request, kSessionCookieName))) {
      co_await RejectUpgrade(*stream, request, http::status::unauthorized,
                             "unauthorized", "operator login required");
      co_return;
    }
    auto ws = std::make_shared<WsStreamImpl<Layer>>(
        websocket::stream<Layer>(std::move(*stream)));
    stream.reset();
    auto upgrade_registration = connections_.Add(
        executor, [weak = std::weak_ptr<WsStream>(ws)]() {
          if (auto locked = weak.lock()) {
            ErrorCode ec;
            locked->LowestSocket().close(ec);
          }
        });
    ErrorCode accept_ec = co_await ws->Accept(request);
    if (accept_ec) {
      co_return;
    }
    auto ui = std::make_shared<UiConnection>(std::move(ws), executor);
    auto registration = connections_.Add(
        executor, [weak = std::weak_ptr<WsConnectionBase>(ui)]() {
          if (auto locked = weak.lock()) {
            locked->Shutdown();
          }
        });
    upgrade_registration.reset();
    (void)registration;
    ui->subscriber = std::make_shared<Subscriber>();
    std::weak_ptr<UiConnection> weak_ui = ui;
    ui->subscriber->deliver = [weak_ui](const std::string& frame) {
      auto connection = weak_ui.lock();
      if (connection == nullptr) {
        return;
      }
      asio::post(connection->executor, [connection, frame]() {
        connection->PushFrame(frame);
      });
    };
    broadcaster_->Subscribe(ui->subscriber);
    asio::co_spawn(executor, ui->SenderLoop(), asio::detached);
    co_await ui->ReceiverLoop();
    co_return;
  }

  co_await RejectUpgrade(*stream, request, http::status::not_found,
                         "not_found", "unknown websocket endpoint");
}

bool HttpServer::Impl::IsOperatorAuthorized(
    const http::request<http::string_body>& request) {
  return cookie_sessions_.Validate(
      ExtractCookie(request, kSessionCookieName));
}

bool HttpServer::Impl::FindWorkerCredential(std::string_view token,
                                            WorkerCredential* credential) {
  if (token.empty()) {
    return false;
  }
  const common::Sha256Digest digest = common::Sha256Digest::Compute(token);
  for (const WorkerCredential& candidate : config_.worker_credentials) {
    if (digest.ConstantTimeEquals(candidate.token_hash)) {
      *credential = candidate;
      return true;
    }
  }
  return false;
}

http::response<http::string_body> HttpServer::Impl::HandleLogin(
    const http::request<http::string_body>& request) {
  auto parsed = ParseJsonObject(request.body());
  if (!parsed.ok()) {
    return MakeErrorResponse(http::status::bad_request, "invalid_json",
                             parsed.error(), request);
  }
  const json::object object = std::move(parsed).TakeValue();
  const json::value* token_value = object.if_contains("token");
  if (token_value == nullptr || !token_value->is_string()) {
    return MakeErrorResponse(http::status::bad_request, "invalid_request",
                             "token is required", request);
  }
  const common::Sha256Digest presented_hash =
      common::Sha256Digest::Compute(token_value->as_string());
  if (!presented_hash.ConstantTimeEquals(config_.operator_token_hash)) {
    LOG(WARNING) << "operator login rejected";
    return MakeErrorResponse(http::status::unauthorized, "invalid_token",
                             "invalid operator token", request);
  }
  const std::string session_token = cookie_sessions_.Create();
  if (session_token.empty()) {
    return MakeErrorResponse(http::status::internal_server_error,
                             "internal_error", "failed to create session",
                             request);
  }
  json::object body;
  body["ok"] = true;
  http::response<http::string_body> response = MakeJsonResponse(
      http::status::ok, json::value(std::move(body)), request);
  std::string cookie = std::string(kSessionCookieName) + "=" +
                       session_token +
                       "; HttpOnly; SameSite=Strict; Path=/; Max-Age=43200";
  if (!config_.tls_cert_path.empty()) {
    cookie += "; Secure";
  }
  response.set(http::field::set_cookie, cookie);
  return response;
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::HandleRevokeMachine(
    std::string machine_id, const http::request<http::string_body>& request) {
  const Executor executor = co_await asio::this_coro::executor;
  auto result = co_await RunAsync<bool>(
      executor, [this, machine_id](Store::BoolCompletion complete) {
        store_->RevokeMachineAsync(machine_id, std::move(complete));
      });
  if (!result.ok()) {
    LOG(ERROR) << "revoke failed: " << result.error();
    co_return MakeErrorResponse(http::status::internal_server_error,
                                "store_error", "revoke failed", request);
  }
  if (!result.value()) {
    co_return MakeErrorResponse(http::status::not_found, "not_found",
                                "machine not found", request);
  }
  LOG(INFO) << "revoked machine token: machine_id=" << machine_id;
  DisconnectRevokedWorkers(machine_id);
  broadcaster_->Broadcast(protocol::BuildMachineNotification(machine_id));
  json::object body;
  body["ok"] = true;
  body["machine_id"] = machine_id;
  body["revoked"] = true;
  co_return MakeJsonResponse(http::status::ok,
                             json::value(std::move(body)), request);
}

void HttpServer::Impl::RegisterWorker(
    const std::shared_ptr<WorkerConnection>& worker) {
  std::lock_guard<std::mutex> lock(workers_mutex_);
  workers_.push_back(worker);
}

void HttpServer::Impl::DisconnectRevokedWorkers(const std::string& machine_id) {
  std::vector<std::shared_ptr<WorkerConnection>> targets;
  {
    std::lock_guard<std::mutex> lock(workers_mutex_);
    auto it = workers_.begin();
    while (it != workers_.end()) {
      if (auto worker = it->lock()) {
        if (worker->machine_id == machine_id) {
          targets.push_back(std::move(worker));
        }
        ++it;
      } else {
        it = workers_.erase(it);
      }
    }
  }
  for (const auto& worker : targets) {
    asio::post(worker->executor, [worker]() {
      worker->PushFrame(protocol::BuildError("machine_revoked",
                                             "machine token has been revoked"));
      worker->RequestCloseAfterFlush();
    });
  }
}

asio::awaitable<http::response<http::string_body>>
HttpServer::Impl::RouteHttp(const http::request<http::string_body>& request) {
  const std::string_view target = request.target();
  std::string_view path = target;
  std::string_view query;
  const std::size_t query_pos = target.find('?');
  if (query_pos != std::string_view::npos) {
    path = target.substr(0, query_pos);
    query = target.substr(query_pos + 1);
  }
  const bool is_get = request.method() == http::verb::get;
  const bool is_post = request.method() == http::verb::post;

  if (is_get && path == "/healthz") {
    json::object body;
    body["status"] = "ok";
    body["version"] = common::kVersion;
    co_return MakeJsonResponse(http::status::ok,
                               json::value(std::move(body)), request);
  }

  if (path == "/" || path == "/app.js" || path == "/app.css") {
    if (!is_get) {
      co_return MakeErrorResponse(http::status::method_not_allowed,
                                  "method_not_allowed", "GET required",
                                  request);
    }
    if (path == "/") {
      co_return MakeAssetResponse(kIndexHtml, "text/html; charset=utf-8",
                                  request);
    }
    if (path == "/app.js") {
      co_return MakeAssetResponse(kAppJs, "text/javascript; charset=utf-8",
                                  request);
    }
    co_return MakeAssetResponse(kAppCss, "text/css; charset=utf-8", request);
  }

  if (is_post && path == "/api/login") {
    co_return HandleLogin(request);
  }

  if (path.starts_with("/api/")) {
    if (!IsOperatorAuthorized(request)) {
      co_return MakeErrorResponse(http::status::unauthorized, "unauthorized",
                                  "operator login required", request);
    }
    if (is_post && path.starts_with("/api/machines/") &&
        path.ends_with("/revoke")) {
      constexpr std::string_view kPrefix = "/api/machines/";
      constexpr std::string_view kSuffix = "/revoke";
      if (path.size() > kPrefix.size() + kSuffix.size()) {
        const std::string_view machine_id = path.substr(
            kPrefix.size(), path.size() - kPrefix.size() - kSuffix.size());
        if (!machine_id.empty() &&
            machine_id.find('/') == std::string_view::npos) {
          co_return co_await HandleRevokeMachine(std::string(machine_id),
                                                 request);
        }
      }
      co_return MakeErrorResponse(http::status::not_found, "not_found",
                                  "machine not found", request);
    }
    if (is_get) {
      const SnapshotRoute* route = FindSnapshotRoute(path);
      if (route != nullptr) {
        auto params = ParseQueryParams(query);
        if (!params.ok()) {
          co_return MakeErrorResponse(http::status::bad_request,
                                      "invalid_query", params.error(),
                                      request);
        }
        const Executor executor = co_await asio::this_coro::executor;
        auto result =
            co_await RunSnapshot(executor, store_, *route, common::NowMillis(),
                                 params.value());
        if (!result.ok()) {
          LOG(ERROR) << "snapshot failed: " << result.error();
          co_return MakeErrorResponse(http::status::internal_server_error,
                                      "store_error", "snapshot failed",
                                      request);
        }
        co_return MakeJsonResponse(http::status::ok, result.value(), request);
      }
    }
    co_return MakeErrorResponse(http::status::not_found, "not_found",
                                "unknown API route", request);
  }

  co_return MakeErrorResponse(http::status::not_found, "not_found",
                              "not found", request);
}

HttpServer::HttpServer(asio::io_context& io, HubConfig config, Store* store)
    : impl_(std::make_unique<Impl>(io, std::move(config), store)) {}

HttpServer::~HttpServer() = default;

bool HttpServer::Start(std::string* error) { return impl_->Start(error); }

void HttpServer::Stop() { impl_->Stop(); }

std::size_t HttpServer::ActiveConnections() const {
  return impl_->ActiveConnections();
}

}  // namespace agent_hub::hub
