#include "worker/worker.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/json.hpp>
#include <boost/json/object.hpp>
#include <boost/system/error_code.hpp>
#include <glog/logging.h>

#include "common/crypto.h"
#include "common/result.h"
#include "common/version.h"
#include "protocol/messages.h"

namespace agent_hub::worker {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace json = boost::json;
namespace websocket = beast::websocket;

using ErrorCode = boost::system::error_code;
using tcp = asio::ip::tcp;
using Clock = std::chrono::steady_clock;

constexpr auto kConnectTimeout = std::chrono::seconds(5);
constexpr auto kStableConnection = std::chrono::seconds(1);

std::chrono::milliseconds JitteredDelay(std::chrono::milliseconds base,
                                        int max_ms) {
  std::uint32_t random_value = 0;
  const std::string random_hex = common::RandomHex(4);
  for (const char c : random_hex) {
    random_value <<= 4;
    if (c >= '0' && c <= '9') {
      random_value |= static_cast<std::uint32_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      random_value |= static_cast<std::uint32_t>(c - 'a' + 10);
    }
  }
  const std::int64_t base_ms = base.count();
  const std::int64_t extra =
      static_cast<std::int64_t>(random_value) % (base_ms / 2 + 1);
  const std::int64_t delay = std::min<std::int64_t>(
      base_ms + extra, static_cast<std::int64_t>(max_ms));
  return std::chrono::milliseconds(delay);
}

}  // namespace

struct ConnectionResult {
  bool registered = false;
  bool once_drained = false;
};

class Connection : public std::enable_shared_from_this<Connection> {
 public:
  Connection(WorkerRuntime::Executor executor, const WorkerConfig* config,
             Spool* spool, bool once)
      : executor_(std::move(executor)),
        config_(config),
        spool_(spool),
        once_(once),
        wake_timer_(executor_),
        reader_done_timer_(executor_) {}

  void Wake() { wake_timer_.cancel(); }

  void Stop() {
    if (closed_) {
      return;
    }
    closed_ = true;
    stop_requested_ = true;
    wake_timer_.cancel();
    if (ws_ != nullptr) {
      ErrorCode ec;
      ws_->next_layer().socket().shutdown(tcp::socket::shutdown_both, ec);
      ws_->next_layer().socket().close(ec);
    }
  }

  asio::awaitable<ConnectionResult> Run() {
    ConnectionResult result;
    if (!co_await ConnectAndUpgrade()) {
      co_return result;
    }
    if (!co_await SendHello()) {
      ws_.reset();
      co_return result;
    }
    auto first_frame = co_await ReadTextFrame();
    if (!first_frame.ok()) {
      LOG(WARNING) << "worker handshake failed: " << first_frame.error();
      ws_.reset();
      co_return result;
    }
    if (!co_await HandleHandshakeResponse(first_frame.value(), &result)) {
      ws_.reset();
      co_return result;
    }

    auto self = shared_from_this();
    asio::co_spawn(
        executor_,
        [self]() -> asio::awaitable<void> { co_await self->ReaderLoop(); },
        asio::detached);

    co_await SendLoop();

    closed_ = true;
    wake_timer_.cancel();
    if (ws_ != nullptr) {
      ErrorCode ec;
      ws_->next_layer().socket().shutdown(tcp::socket::shutdown_both, ec);
      ws_->next_layer().socket().close(ec);
    }
    if (!reader_done_) {
      reader_done_timer_.expires_at(Clock::time_point::max());
      co_await reader_done_timer_.async_wait(
          asio::as_tuple(asio::use_awaitable));
    }
    ws_.reset();
    result.once_drained = once_drained_;
    co_return result;
  }

 private:
  asio::awaitable<bool> ConnectAndUpgrade() {
    if (closed_ || stop_requested_) {
      co_return false;
    }
    tcp::resolver resolver(executor_);
    auto [resolve_ec, endpoints] = co_await resolver.async_resolve(
        config_->hub_url.host, config_->hub_url.port,
        asio::as_tuple(asio::use_awaitable));
    if (resolve_ec) {
      LOG(WARNING) << "worker failed to resolve hub: "
                   << resolve_ec.message();
      co_return false;
    }
    beast::tcp_stream stream(executor_);
    stream.expires_after(kConnectTimeout);
    auto [connect_ec, endpoint] = co_await stream.async_connect(
        endpoints, asio::as_tuple(asio::use_awaitable));
    (void)endpoint;
    if (connect_ec) {
      if (!stop_requested_) {
        LOG(WARNING) << "worker failed to connect to hub: "
                     << connect_ec.message();
      }
      co_return false;
    }
    if (closed_ || stop_requested_) {
      co_return false;
    }
    auto ws = std::make_shared<websocket::stream<beast::tcp_stream>>(
        std::move(stream));
    websocket::stream_base::timeout timeout;
    timeout.handshake_timeout = kConnectTimeout;
    timeout.idle_timeout = websocket::stream_base::none();
    timeout.keep_alive_pings = false;
    ws->set_option(timeout);
    const std::string token = config_->token;
    const std::string user_agent =
        std::string("agent-worker/") + common::kVersion;
    ws->set_option(websocket::stream_base::decorator(
        [token, user_agent](websocket::request_type& request) {
          request.set(http::field::authorization, "Bearer " + token);
          request.set(http::field::user_agent, user_agent);
        }));
    ws_ = std::move(ws);
    auto [handshake_ec] = co_await ws_->async_handshake(
        config_->hub_url.host_header, config_->hub_url.target,
        asio::as_tuple(asio::use_awaitable));
    if (handshake_ec) {
      if (!stop_requested_) {
        LOG(WARNING) << "worker websocket handshake failed: "
                     << handshake_ec.message();
      }
      ErrorCode ec;
      ws_->next_layer().socket().close(ec);
      ws_.reset();
      co_return false;
    }
    ws_->next_layer().expires_never();
    co_return true;
  }

  asio::awaitable<bool> SendHello() {
    protocol::Hello hello;
    hello.protocol_version = protocol::kProtocolVersion;
    hello.machine_id = config_->machine_id;
    hello.hostname = config_->hostname;
    hello.os = config_->os;
    hello.arch = config_->arch;
    hello.worker_version = config_->worker_version;
    hello.capabilities = config_->capabilities;
    hello.resume_cursors = spool_->ResumeCursors();
    const bool sent = co_await SendFrame(protocol::BuildHello(hello));
    co_return sent;
  }

  asio::awaitable<bool> HandleHandshakeResponse(std::string_view text,
                                                ConnectionResult* result) {
    auto parsed = protocol::ParseJson(text);
    if (!parsed.ok()) {
      LOG(WARNING) << "worker received invalid handshake frame: "
                   << parsed.error();
      co_return false;
    }
    json::value value = std::move(parsed).TakeValue();
    auto type_result = protocol::GetMessageType(value);
    if (!type_result.ok() || !value.is_object()) {
      LOG(WARNING) << "worker received invalid handshake message";
      co_return false;
    }
    const json::object& object = value.as_object();
    const std::string_view type = type_result.value();
    if (type == protocol::message_type::kWelcome) {
      auto welcome = protocol::ParseWelcome(object);
      if (!welcome.ok()) {
        LOG(WARNING) << "worker received invalid welcome: "
                     << welcome.error();
        co_return false;
      }
      if (welcome.value().protocol_version != protocol::kProtocolVersion) {
        LOG(WARNING) << "worker rejected welcome protocol_version="
                     << welcome.value().protocol_version;
        co_await SendFrame(protocol::BuildError(
            "unsupported_version", "worker protocol version mismatch"));
        co_return false;
      }
      if (welcome.value().machine_id != config_->machine_id) {
        LOG(WARNING) << "worker rejected welcome for machine_id="
                     << welcome.value().machine_id;
        co_await SendFrame(protocol::BuildError(
            "machine_mismatch", "welcome machine_id mismatch"));
        co_return false;
      }
      result->registered = true;
      LOG(INFO) << "worker registered with hub: machine_id="
                << config_->machine_id;
      co_return true;
    }
    if (type == protocol::message_type::kError) {
      auto error = protocol::ParseError(object);
      if (!error.ok()) {
        LOG(WARNING) << "worker received malformed error frame";
        co_return false;
      }
      LOG(WARNING) << "worker registration rejected: code="
                   << error.value().code
                   << " message=" << error.value().message;
      co_return false;
    }
    LOG(WARNING) << "worker received unexpected handshake message type: "
                 << type;
    co_return false;
  }

  asio::awaitable<common::Result<std::string>> ReadTextFrame() {
    beast::flat_buffer buffer;
    auto [ec, bytes] = co_await ws_->async_read(
        buffer, asio::as_tuple(asio::use_awaitable));
    (void)bytes;
    if (ec) {
      co_return common::Result<std::string>::Failure(
          "websocket read failed: " + ec.message());
    }
    if (!ws_->got_text()) {
      co_return common::Result<std::string>::Failure(
          "binary websocket frame not supported");
    }
    co_return common::Result<std::string>::Success(
        beast::buffers_to_string(buffer.data()));
  }

  asio::awaitable<bool> SendFrame(const std::string& text) {
    if (closed_ || ws_ == nullptr) {
      co_return false;
    }
    auto [ec, bytes] = co_await ws_->async_write(
        asio::buffer(text), asio::as_tuple(asio::use_awaitable));
    (void)bytes;
    if (ec) {
      LOG(WARNING) << "worker websocket write failed: " << ec.message();
      closed_ = true;
      co_return false;
    }
    co_return true;
  }

  asio::awaitable<void> SendLoop() {
    Clock::time_point next_heartbeat =
        Clock::now() +
        std::chrono::milliseconds(config_->heartbeat_interval_ms);
    while (!closed_ && !stop_requested_) {
      if (once_ && spool_->Pending().empty()) {
        once_drained_ = true;
        closed_ = true;
        break;
      }
      if (!once_) {
        const Clock::time_point now = Clock::now();
        if (now >= next_heartbeat) {
          if (!co_await SendFrame(protocol::BuildHeartbeat())) {
            break;
          }
          next_heartbeat =
              Clock::now() +
              std::chrono::milliseconds(config_->heartbeat_interval_ms);
        }
      }

      std::vector<protocol::IncomingEvent> batch;
      std::map<std::string, std::int64_t> batch_max;
      for (const SpoolEvent& event : spool_->Pending()) {
        auto sent_it = sent_seq_.find(event.session_id);
        const std::int64_t last_sent =
            sent_it == sent_seq_.end() ? 0 : sent_it->second;
        if (event.seq <= last_sent) {
          continue;
        }
        protocol::IncomingEvent incoming;
        incoming.session_id = event.session_id;
        incoming.seq = event.seq;
        incoming.event_type = event.event_type;
        incoming.payload = event.payload;
        batch.push_back(std::move(incoming));
        auto [max_it, inserted] =
            batch_max.try_emplace(event.session_id, event.seq);
        if (!inserted) {
          max_it->second = std::max(max_it->second, event.seq);
        }
        if (batch.size() == protocol::kMaxEventsPerBatch) {
          break;
        }
      }
      if (!batch.empty()) {
        if (!co_await SendFrame(protocol::BuildEvents(batch))) {
          break;
        }
        for (const auto& [session_id, seq] : batch_max) {
          auto [sent_it, inserted] = sent_seq_.try_emplace(session_id, seq);
          if (!inserted) {
            sent_it->second = std::max(sent_it->second, seq);
          }
        }
        continue;
      }

      wake_timer_.expires_at(
          once_ ? Clock::time_point::max() : next_heartbeat);
      co_await wake_timer_.async_wait(asio::as_tuple(asio::use_awaitable));
    }
  }

  asio::awaitable<void> ReaderLoop() {
    while (!closed_) {
      auto frame = co_await ReadTextFrame();
      if (!frame.ok()) {
        if (!closed_) {
          LOG(WARNING) << "worker connection closed: " << frame.error();
        }
        break;
      }
      ProcessHubFrame(frame.value());
      if (closed_) {
        break;
      }
    }
    reader_done_ = true;
    closed_ = true;
    reader_done_timer_.cancel();
    wake_timer_.cancel();
  }

  void ProcessHubFrame(std::string_view text) {
    auto parsed = protocol::ParseJson(text);
    if (!parsed.ok()) {
      LOG(WARNING) << "worker received malformed hub frame: "
                   << parsed.error();
      return;
    }
    json::value value = std::move(parsed).TakeValue();
    auto type_result = protocol::GetMessageType(value);
    if (!type_result.ok() || !value.is_object()) {
      LOG(WARNING) << "worker received invalid hub message";
      return;
    }
    const json::object& object = value.as_object();
    const std::string_view type = type_result.value();
    if (type == protocol::message_type::kCursorAck) {
      auto ack = protocol::ParseCursorAck(object);
      if (!ack.ok()) {
        LOG(WARNING) << "worker received invalid cursor_ack: "
                     << ack.error();
        return;
      }
      spool_->Acknowledge(ack.value().session_id, ack.value().acked_seq);
      Wake();
      return;
    }
    if (type == protocol::message_type::kError) {
      auto error = protocol::ParseError(object);
      if (!error.ok()) {
        LOG(WARNING) << "worker received malformed error frame";
        return;
      }
      LOG(WARNING) << "hub reported error: code=" << error.value().code
                   << " message=" << error.value().message;
      if (error.value().code == "machine_revoked" ||
          error.value().code == "token_revoked" ||
          error.value().code == "unsupported_version" ||
          error.value().code == "machine_mismatch") {
        closed_ = true;
      } else {
        // The hub may have rejected a batch or heartbeat without closing the
        // socket; clear send state so unacknowledged events are retried.
        sent_seq_.clear();
        Wake();
      }
      return;
    }
    LOG(WARNING) << "worker received unsupported hub message type: " << type;
  }

  WorkerRuntime::Executor executor_;
  const WorkerConfig* config_;
  Spool* spool_;
  bool once_;
  std::shared_ptr<websocket::stream<beast::tcp_stream>> ws_;
  asio::steady_timer wake_timer_;
  asio::steady_timer reader_done_timer_;
  std::map<std::string, std::int64_t> sent_seq_;
  bool closed_ = false;
  bool stop_requested_ = false;
  bool reader_done_ = false;
  bool once_drained_ = false;
};

WorkerRuntime::WorkerRuntime(asio::io_context* io, WorkerConfig config)
    : config_(std::move(config)),
      strand_(asio::make_strand(io->get_executor())),
      spool_(config_.spool_path, config_.max_spool_bytes),
      backoff_timer_(strand_) {}

WorkerRuntime::~WorkerRuntime() {
  if (ingest_ != nullptr) {
    ingest_->Stop();
  }
  spool_.Close();
}

WorkerRuntime::Executor WorkerRuntime::executor() const { return strand_; }

bool WorkerRuntime::Start(std::string* error) {
  if (started_) {
    return true;
  }
  if (!spool_.Open(error)) {
    return false;
  }
  if (config_.command == "run") {
    auto append = [this](std::string session_id, std::string event_type,
                         json::value payload) {
      auto appended =
          spool_.Append(std::move(session_id), std::move(event_type),
                        std::move(payload));
      if (appended.ok()) {
        WakeActiveConnection();
      }
      return appended;
    };
    ingest_ = std::make_unique<IngestServer>(
        strand_, config_.ingest_bind, config_.ingest_port,
        config_.ingest_token_hash, std::move(append));
    if (!ingest_->Start(error)) {
      ingest_.reset();
      spool_.Close();
      return false;
    }
  }
  started_ = true;
  return true;
}

void WorkerRuntime::WakeActiveConnection() {
  if (auto connection = active_connection_.lock()) {
    connection->Wake();
  }
}

void WorkerRuntime::RequestStop() {
  asio::post(strand_, [this]() {
    if (stop_requested_) {
      return;
    }
    stop_requested_ = true;
    backoff_timer_.cancel();
    if (auto connection = active_connection_.lock()) {
      connection->Stop();
    }
    if (ingest_ != nullptr) {
      ingest_->Stop();
    }
  });
}

asio::awaitable<int> WorkerRuntime::Run() {
  if (config_.command == "once") {
    co_return co_await RunOnce();
  }
  co_return co_await RunService();
}

asio::awaitable<int> WorkerRuntime::RunOnce() {
  auto connection =
      std::make_shared<Connection>(strand_, &config_, &spool_, true);
  active_connection_ = connection;
  ConnectionResult result = co_await connection->Run();
  active_connection_.reset();
  co_return result.once_drained ? 0 : 1;
}

asio::awaitable<int> WorkerRuntime::RunService() {
  std::chrono::milliseconds backoff(
      static_cast<std::int64_t>(config_.reconnect_min_ms));
  const std::chrono::milliseconds min_backoff(
      static_cast<std::int64_t>(config_.reconnect_min_ms));
  const std::chrono::milliseconds max_backoff(
      static_cast<std::int64_t>(config_.reconnect_max_ms));
  while (!stop_requested_) {
    auto connection =
        std::make_shared<Connection>(strand_, &config_, &spool_, false);
    active_connection_ = connection;
    const Clock::time_point started = Clock::now();
    ConnectionResult result = co_await connection->Run();
    active_connection_.reset();
    if (stop_requested_) {
      break;
    }
    const bool stable =
        result.registered && (Clock::now() - started) >= kStableConnection;
    const std::chrono::milliseconds base = stable ? min_backoff : backoff;
    const std::chrono::milliseconds delay =
        JitteredDelay(base, config_.reconnect_max_ms);
    if (stable) {
      backoff = min_backoff;
    } else {
      backoff = std::min(max_backoff, backoff * 2);
    }
    if (stop_requested_) {
      break;
    }
    LOG(WARNING) << "worker reconnecting to hub in " << delay.count() << " ms";
    backoff_timer_.expires_after(delay);
    co_await backoff_timer_.async_wait(asio::as_tuple(asio::use_awaitable));
  }
  if (ingest_ != nullptr) {
    ingest_->Stop();
  }
  co_return 0;
}

}  // namespace agent_hub::worker
