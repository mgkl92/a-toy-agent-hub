#include "hub/http_server.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/json.hpp>
#include <boost/system/error_code.hpp>
#include <glog/logging.h>

#include "app_css.h"
#include "app_js.h"
#include "common/crypto.h"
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
namespace websocket = beast::websocket;
namespace json = boost::json;

using tcp = asio::ip::tcp;
using ErrorCode = boost::system::error_code;
using Executor = asio::any_io_executor;

constexpr std::uint64_t kMaxHeaderBytes = 8 * 1024;
constexpr std::uint64_t kMaxBodyBytes = 256 * 1024;
constexpr auto kHttpIdleTimeout = std::chrono::seconds(30);
constexpr std::int64_t kSessionTtlMs = 12LL * 60 * 60 * 1000;
constexpr std::size_t kMaxOutgoingFrames = 64;
constexpr int kDefaultEventLimit = 200;
constexpr int kMaxEventLimit = 500;
constexpr char kServerName[] = "agent-hub";
constexpr char kSessionCookieName[] = "agent_hub_session";

http::response<http::string_body> MakeJsonResponse(
    http::status status, const json::value& body,
    const http::request<http::string_body>& request) {
  http::response<http::string_body> response{status, request.version()};
  response.set(http::field::server, kServerName);
  response.set(http::field::content_type, "application/json; charset=utf-8");
  response.body() = protocol::SerializeJson(body);
  response.keep_alive(request.keep_alive());
  response.prepare_payload();
  return response;
}

http::response<http::string_body> MakeErrorResponse(
    http::status status, std::string_view code, std::string_view message,
    const http::request<http::string_body>& request) {
  json::object body;
  body["error"] = code;
  body["message"] = message;
  return MakeJsonResponse(status, json::value(std::move(body)), request);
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
bool ParseJsonObject(std::string_view text, json::object* out,
                     std::string* error) {
  json::value value;
  if (!protocol::ParseJson(text, &value, error)) {
    return false;
  }
  if (!value.is_object()) {
    if (error != nullptr) {
      *error = "body must be a JSON object";
    }
    return false;
  }
  *out = std::move(value.as_object());
  return true;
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

std::string ExtractBearerToken(
    const http::request<http::string_body>& request) {
  const auto it = request.find(http::field::authorization);
  if (it == request.end()) {
    return {};
  }
  const std::string_view header = it->value();
  constexpr std::string_view kPrefix = "Bearer ";
  if (header.size() <= kPrefix.size() ||
      header.substr(0, kPrefix.size()) != kPrefix) {
    return {};
  }
  return std::string(header.substr(kPrefix.size()));
}

int ParseEventLimit(std::string_view query) {
  int limit = kDefaultEventLimit;
  const std::size_t pos = query.find("limit=");
  if (pos == std::string_view::npos) {
    return limit;
  }
  std::string_view value = query.substr(pos + 6);
  const std::size_t amp = value.find('&');
  if (amp != std::string_view::npos) {
    value = value.substr(0, amp);
  }
  int parsed = 0;
  const auto [ptr, ec] =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (ec == std::errc() && ptr == value.data() + value.size()) {
    limit = std::clamp(parsed, 1, kMaxEventLimit);
  }
  return limit;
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

// One worker WebSocket connection. All frame queue state is touched only on
// `executor` (the connection's strand); store completions hop back here.
struct WorkerConnection
    : public std::enable_shared_from_this<WorkerConnection> {
  using Ws = websocket::stream<beast::tcp_stream>;

  Ws ws;
  Executor executor;
  Store* store;
  std::shared_ptr<Broadcaster> broadcaster;
  std::string machine_id;
  std::string token_hash;

  bool registered = false;
  bool closing = false;
  std::deque<std::string> outgoing;
  asio::steady_timer wake;

  WorkerConnection(Ws ws_in, Executor ex, Store* store_in,
                   std::shared_ptr<Broadcaster> broadcaster_in,
                   std::string machine_id_in, std::string token_hash_in)
      : ws(std::move(ws_in)),
        executor(std::move(ex)),
        store(store_in),
        broadcaster(std::move(broadcaster_in)),
        machine_id(std::move(machine_id_in)),
        token_hash(std::move(token_hash_in)),
        wake(executor) {}

  void CloseSocket() {
    ErrorCode ec;
    ws.next_layer().socket().close(ec);
  }

  // Must run on `executor`.
  void PushFrame(std::string frame) {
    if (closing) {
      return;
    }
    if (outgoing.size() >= kMaxOutgoingFrames) {
      closing = true;
      outgoing.clear();
      wake.cancel();
      CloseSocket();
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

  void CloseFromReceiver() {
    closing = true;
    outgoing.clear();
    wake.cancel();
    CloseSocket();
  }

  asio::awaitable<void> SenderLoop() {
    auto self = shared_from_this();
    for (;;) {
      if (!self->outgoing.empty()) {
        std::string frame = std::move(self->outgoing.front());
        self->outgoing.pop_front();
        auto [ec, bytes] = co_await self->ws.async_write(
            asio::buffer(frame), asio::as_tuple(asio::use_awaitable));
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
      auto [ec, bytes] = co_await self->ws.async_read(
          buffer, asio::as_tuple(asio::use_awaitable));
      (void)bytes;
      if (ec) {
        break;
      }
      const bool is_text = self->ws.got_text();
      std::string text = beast::buffers_to_string(buffer.data());
      buffer.consume(buffer.size());
      if (!is_text) {
        self->PushFrame(protocol::BuildError("binary_not_supported",
                                             "worker frames must be text"));
        continue;
      }
      self->HandleFrame(text);
    }
    self->CloseFromReceiver();
  }

  void HandleFrame(std::string_view text) {
    json::value parsed;
    std::string error;
    if (!protocol::ParseJson(text, &parsed, &error)) {
      PushFrame(protocol::BuildError("bad_json", error));
      return;
    }
    std::string_view type;
    if (!protocol::GetMessageType(parsed, &type, &error)) {
      PushFrame(protocol::BuildError("invalid_message", error));
      return;
    }
    const json::object& object = parsed.as_object();
    if (type == protocol::message_type::kHello) {
      HandleHello(object);
    } else if (type == protocol::message_type::kHeartbeat) {
      HandleHeartbeat(object);
    } else if (type == protocol::message_type::kEvents) {
      HandleEvents(object);
    } else {
      PushFrame(protocol::BuildError(
          "unknown_type", "unsupported message type: " + std::string(type)));
    }
  }

  void HandleHello(const json::object& object) {
    if (registered) {
      PushFrame(protocol::BuildError("unexpected_message",
                                     "hello already received"));
      return;
    }
    protocol::Hello hello;
    std::string error;
    if (!protocol::ParseHello(object, &hello, &error)) {
      PushFrame(protocol::BuildError("invalid_hello", error));
      return;
    }
    if (hello.protocol_version != protocol::kProtocolVersion) {
      PushFrame(protocol::BuildError(
          "unsupported_version",
          "hub requires protocol version " +
              std::to_string(protocol::kProtocolVersion)));
      RequestCloseAfterFlush();
      return;
    }
    if (hello.machine_id != machine_id) {
      PushFrame(protocol::BuildError(
          "machine_mismatch", "hello machine_id does not match the token"));
      RequestCloseAfterFlush();
      return;
    }
    registered = true;
    auto self = shared_from_this();
    std::string token_hash_copy = token_hash;
    store->UpsertMachine(
        hello, std::move(token_hash_copy),
        [self, hello](ErrorCode ec) {
          asio::post(self->executor, [self, ec, hello]() {
            if (ec) {
              self->PushFrame(protocol::BuildError(
                  "store_error", "failed to register machine"));
              return;
            }
            self->PushFrame(protocol::BuildWelcome(self->machine_id));
            if (self->broadcaster != nullptr) {
              self->broadcaster->Broadcast(
                  protocol::BuildMachineNotification(self->machine_id));
            }
          });
        });
  }

  void HandleHeartbeat(const json::object& object) {
    if (!registered) {
      PushFrame(protocol::BuildError("not_registered",
                                     "hello required before heartbeat"));
      return;
    }
    std::string error;
    if (!protocol::ParseHeartbeat(object, &error)) {
      PushFrame(protocol::BuildError("invalid_heartbeat", error));
      return;
    }
    auto self = shared_from_this();
    store->TouchMachine(machine_id, common::NowMillis(),
                        [self](ErrorCode ec) {
                          if (!ec) {
                            return;
                          }
                          asio::post(self->executor, [self]() {
                            self->PushFrame(protocol::BuildError(
                                "store_error", "failed to record heartbeat"));
                          });
                        });
  }

  void HandleEvents(const json::object& object) {
    if (!registered) {
      PushFrame(protocol::BuildError("not_registered",
                                     "hello required before events"));
      return;
    }
    protocol::EventBatch batch;
    std::string error;
    if (!protocol::ParseEventBatch(object, &batch, &error)) {
      PushFrame(protocol::BuildError("invalid_events", error));
      return;
    }
    if (batch.events.empty()) {
      return;
    }
    auto self = shared_from_this();
    store->RecordEventBatch(
        machine_id, std::move(batch.events),
        [self](ErrorCode ec, EventBatchResult result) {
          asio::post(self->executor,
                     [self, ec, result = std::move(result)]() mutable {
                       if (ec) {
                         self->PushFrame(protocol::BuildError(
                             "store_error", "failed to record events"));
                         return;
                       }
                       for (const CursorAck& ack : result.acks) {
                         self->PushFrame(protocol::BuildCursorAck(
                             ack.session_id, ack.acked_seq));
                       }
                       if (self->broadcaster != nullptr) {
                         for (const AcceptedEvent& accepted : result.accepted) {
                           self->broadcaster->Broadcast(
                               protocol::BuildEventNotification(
                                   self->machine_id, accepted.id,
                                   accepted.session_id, accepted.seq,
                                   accepted.event_type, accepted.payload,
                                   accepted.received_at_ms));
                         }
                       }
                     });
        });
  }
};

// One authenticated browser WebSocket connection. Slow consumers are
// disconnected once their bounded queue overflows.
struct UiConnection : public std::enable_shared_from_this<UiConnection> {
  using Ws = websocket::stream<beast::tcp_stream>;

  Ws ws;
  Executor executor;
  std::shared_ptr<Subscriber> subscriber;
  bool closing = false;
  std::deque<std::string> outgoing;
  asio::steady_timer wake;

  UiConnection(Ws ws_in, Executor ex)
      : ws(std::move(ws_in)),
        executor(std::move(ex)),
        wake(executor) {}

  void CloseSocket() {
    ErrorCode ec;
    ws.next_layer().socket().close(ec);
  }

  // Must run on `executor`.
  void PushFrameOnExecutor(std::string frame) {
    if (closing) {
      return;
    }
    if (outgoing.size() >= kMaxOutgoingFrames) {
      closing = true;
      outgoing.clear();
      wake.cancel();
      CloseSocket();
      return;
    }
    outgoing.push_back(std::move(frame));
    wake.cancel();
  }

  void CloseFromReceiver() {
    closing = true;
    outgoing.clear();
    wake.cancel();
    CloseSocket();
  }

  asio::awaitable<void> SenderLoop() {
    auto self = shared_from_this();
    for (;;) {
      if (!self->outgoing.empty()) {
        std::string frame = std::move(self->outgoing.front());
        self->outgoing.pop_front();
        auto [ec, bytes] = co_await self->ws.async_write(
            asio::buffer(frame), asio::as_tuple(asio::use_awaitable));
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
      auto [ec, bytes] = co_await self->ws.async_read(
          buffer, asio::as_tuple(asio::use_awaitable));
      (void)bytes;
      if (ec) {
        break;
      }
      // Browser -> hub messages are not part of the v1 protocol; consume and
      // ignore them so ping/pong and close frames stay well-behaved.
      buffer.consume(buffer.size());
    }
    self->CloseFromReceiver();
  }
};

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

 private:
  asio::awaitable<void> AcceptLoop(std::shared_ptr<tcp::acceptor> acceptor);
  asio::awaitable<void> HandleConnection(tcp::socket socket);
  asio::awaitable<void> HandleUpgrade(beast::tcp_stream stream,
                                      http::request<http::string_body> request);
  asio::awaitable<void> RejectUpgrade(
      beast::tcp_stream stream,
      const http::request<http::string_body>& request, http::status status,
      std::string_view code, std::string_view message);

  http::response<http::string_body> RouteHttp(
      const http::request<http::string_body>& request);
  http::response<http::string_body> HandleLogin(
      const http::request<http::string_body>& request);
  bool IsOperatorAuthorized(
      const http::request<http::string_body>& request);
  bool FindWorkerCredential(std::string_view token,
                            WorkerCredential* credential);

  template <typename Fn>
  http::response<http::string_body> MakeSnapshotResponse(
      const http::request<http::string_body>& request, Fn fn) {
    json::value body;
    std::string error;
    if (!fn(&body, &error)) {
      LOG(ERROR) << "snapshot failed: " << error;
      return MakeErrorResponse(http::status::internal_server_error,
                               "store_error", "snapshot failed", request);
    }
    return MakeJsonResponse(http::status::ok, body, request);
  }

  asio::io_context& io_;
  HubConfig config_;
  Store* store_;
  std::shared_ptr<Broadcaster> broadcaster_;
  CookieSessions cookie_sessions_;
  std::shared_ptr<tcp::acceptor> acceptor_;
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
  if (acceptor_ == nullptr) {
    return;
  }
  ErrorCode ec;
  acceptor_->close(ec);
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
    asio::co_spawn(strand, HandleConnection(std::move(socket)),
                   asio::detached);
  }
}

asio::awaitable<void> HttpServer::Impl::HandleConnection(tcp::socket socket) {
  beast::tcp_stream stream(std::move(socket));
  beast::flat_buffer buffer;
  for (;;) {
    http::request_parser<http::string_body> parser;
    parser.body_limit(kMaxBodyBytes);
    parser.header_limit(kMaxHeaderBytes);
    stream.expires_after(kHttpIdleTimeout);
    auto [ec, bytes] = co_await http::async_read(
        stream, buffer, parser, asio::as_tuple(asio::use_awaitable));
    (void)bytes;
    if (ec) {
      co_return;
    }
    http::request<http::string_body> request = parser.release();
    if (websocket::is_upgrade(request)) {
      co_await HandleUpgrade(std::move(stream), std::move(request));
      co_return;
    }
    http::response<http::string_body> response = RouteHttp(request);
    const bool keep_alive = response.keep_alive();
    stream.expires_after(kHttpIdleTimeout);
    auto [write_ec, written] = co_await http::async_write(
        stream, response, asio::as_tuple(asio::use_awaitable));
    (void)written;
    if (write_ec || !keep_alive) {
      co_return;
    }
  }
}

asio::awaitable<void> HttpServer::Impl::RejectUpgrade(
    beast::tcp_stream stream,
    const http::request<http::string_body>& request, http::status status,
    std::string_view code, std::string_view message) {
  http::response<http::string_body> response =
      MakeErrorResponse(status, code, message, request);
  response.keep_alive(false);
  response.set(http::field::connection, "close");
  stream.expires_after(kHttpIdleTimeout);
  co_await http::async_write(stream, response,
                             asio::as_tuple(asio::use_awaitable));
}

asio::awaitable<void> HttpServer::Impl::HandleUpgrade(
    beast::tcp_stream stream, http::request<http::string_body> request) {
  std::string_view target = request.target();
  const std::size_t query_pos = target.find('?');
  if (query_pos != std::string_view::npos) {
    target = target.substr(0, query_pos);
  }
  const Executor executor = co_await asio::this_coro::executor;

  if (target == "/ws/worker") {
    WorkerCredential credential;
    if (!FindWorkerCredential(ExtractBearerToken(request), &credential)) {
      co_await RejectUpgrade(std::move(stream), request,
                             http::status::unauthorized, "unauthorized",
                             "valid worker bearer token required");
      co_return;
    }
    websocket::stream<beast::tcp_stream> ws(std::move(stream));
    ws.set_option(
        websocket::stream_base::timeout::suggested(beast::role_type::server));
    auto [ec] =
        co_await ws.async_accept(request, asio::as_tuple(asio::use_awaitable));
    if (ec) {
      co_return;
    }
    ws.text(true);
    ws.next_layer().expires_never();
    auto connection = std::make_shared<WorkerConnection>(
        std::move(ws), executor, store_, broadcaster_, credential.machine_id,
        credential.token_sha256_hex);
    LOG(INFO) << "worker connected: machine_id=" << credential.machine_id;
    asio::co_spawn(executor, connection->SenderLoop(), asio::detached);
    co_await connection->ReceiverLoop();
    LOG(INFO) << "worker disconnected: machine_id=" << credential.machine_id;
    co_return;
  }

  if (target == "/ws/ui") {
    if (!cookie_sessions_.Validate(
            ExtractCookie(request, kSessionCookieName))) {
      co_await RejectUpgrade(std::move(stream), request,
                             http::status::unauthorized, "unauthorized",
                             "operator login required");
      co_return;
    }
    websocket::stream<beast::tcp_stream> ws(std::move(stream));
    ws.set_option(
        websocket::stream_base::timeout::suggested(beast::role_type::server));
    auto [ec] =
        co_await ws.async_accept(request, asio::as_tuple(asio::use_awaitable));
    if (ec) {
      co_return;
    }
    ws.text(true);
    ws.next_layer().expires_never();
    auto ui = std::make_shared<UiConnection>(std::move(ws), executor);
    ui->subscriber = std::make_shared<Subscriber>();
    std::weak_ptr<UiConnection> weak_ui = ui;
    ui->subscriber->deliver = [weak_ui](const std::string& frame) {
      auto connection = weak_ui.lock();
      if (connection == nullptr) {
        return;
      }
      asio::post(connection->executor, [connection, frame]() {
        connection->PushFrameOnExecutor(frame);
      });
    };
    broadcaster_->Subscribe(ui->subscriber);
    asio::co_spawn(executor, ui->SenderLoop(), asio::detached);
    co_await ui->ReceiverLoop();
    co_return;
  }

  co_await RejectUpgrade(std::move(stream), request, http::status::not_found,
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
  const std::string hash = common::Sha256Hex(token);
  for (const WorkerCredential& candidate : config_.worker_credentials) {
    if (common::ConstantTimeEquals(hash, candidate.token_sha256_hex)) {
      *credential = candidate;
      return true;
    }
  }
  return false;
}

http::response<http::string_body> HttpServer::Impl::HandleLogin(
    const http::request<http::string_body>& request) {
  json::object object;
  std::string error;
  if (!ParseJsonObject(request.body(), &object, &error)) {
    return MakeErrorResponse(http::status::bad_request, "invalid_json", error,
                             request);
  }
  const json::value* token_value = object.if_contains("token");
  if (token_value == nullptr || !token_value->is_string()) {
    return MakeErrorResponse(http::status::bad_request, "invalid_request",
                             "token is required", request);
  }
  const std::string presented_hash =
      common::Sha256Hex(token_value->as_string());
  if (!common::ConstantTimeEquals(presented_hash,
                                  config_.operator_token_sha256_hex)) {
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
  response.set(http::field::set_cookie,
               std::string(kSessionCookieName) + "=" + session_token +
                   "; HttpOnly; SameSite=Strict; Path=/; Max-Age=43200");
  return response;
}

http::response<http::string_body> HttpServer::Impl::RouteHttp(
    const http::request<http::string_body>& request) {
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
    return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                            request);
  }

  if (path == "/" || path == "/app.js" || path == "/app.css") {
    if (!is_get) {
      return MakeErrorResponse(http::status::method_not_allowed,
                               "method_not_allowed", "GET required", request);
    }
    if (path == "/") {
      return MakeAssetResponse(kIndexHtml, "text/html; charset=utf-8",
                               request);
    }
    if (path == "/app.js") {
      return MakeAssetResponse(kAppJs, "text/javascript; charset=utf-8",
                               request);
    }
    return MakeAssetResponse(kAppCss, "text/css; charset=utf-8", request);
  }

  if (is_post && path == "/api/login") {
    return HandleLogin(request);
  }

  if (path.starts_with("/api/")) {
    if (!IsOperatorAuthorized(request)) {
      return MakeErrorResponse(http::status::unauthorized, "unauthorized",
                               "operator login required", request);
    }
    if (is_get && path == "/api/machines") {
      const std::int64_t now_ms = common::NowMillis();
      return MakeSnapshotResponse(request, [this, now_ms](json::value* out,
                                                          std::string* err) {
        return store_->SnapshotMachines(now_ms, out, err);
      });
    }
    if (is_get && path == "/api/sessions") {
      return MakeSnapshotResponse(request, [this](json::value* out,
                                                  std::string* err) {
        return store_->SnapshotSessions(out, err);
      });
    }
    if (is_get && path == "/api/events") {
      const int limit = ParseEventLimit(query);
      return MakeSnapshotResponse(request, [this, limit](json::value* out,
                                                         std::string* err) {
        return store_->SnapshotEvents(limit, out, err);
      });
    }
    if (is_get && path == "/api/tasks") {
      return MakeSnapshotResponse(request, [this](json::value* out,
                                                  std::string* err) {
        return store_->SnapshotTasks(out, err);
      });
    }
    if (is_get && path == "/api/leases") {
      return MakeSnapshotResponse(request, [this](json::value* out,
                                                  std::string* err) {
        return store_->SnapshotLeases(out, err);
      });
    }
    if (is_get && path == "/api/gates") {
      return MakeSnapshotResponse(request, [this](json::value* out,
                                                  std::string* err) {
        return store_->SnapshotGates(out, err);
      });
    }
    if (is_get && path == "/api/checkpoints") {
      return MakeSnapshotResponse(request, [this](json::value* out,
                                                  std::string* err) {
        return store_->SnapshotCheckpoints(out, err);
      });
    }
    return MakeErrorResponse(http::status::not_found, "not_found",
                             "unknown API route", request);
  }

  return MakeErrorResponse(http::status::not_found, "not_found",
                           "not found", request);
}

HttpServer::HttpServer(asio::io_context& io, HubConfig config, Store* store)
    : impl_(std::make_unique<Impl>(io, std::move(config), store)) {}

HttpServer::~HttpServer() = default;

bool HttpServer::Start(std::string* error) { return impl_->Start(error); }

void HttpServer::Stop() { impl_->Stop(); }

}  // namespace agent_hub::hub
