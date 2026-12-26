#include "worker/worker.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/json.hpp>
#include <boost/json/object.hpp>
#include <boost/system/error_code.hpp>
#include <glog/logging.h>
#include <openssl/ssl.h>

#include "common/crypto.h"
#include "common/result.h"
#include "common/version.h"
#include "protocol/checkpoint.h"
#include "protocol/messages.h"
#include "worker/managed_session_manager.h"
#include "worker/pi_web_history.h"
#include "worker/process_executor.h"
#include "worker/task_runner.h"
#include "worker/workspace_manager.h"

namespace agent_hub::worker {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace json = boost::json;
namespace ssl = asio::ssl;
namespace websocket = beast::websocket;

using ErrorCode = boost::system::error_code;
using tcp = asio::ip::tcp;
using Clock = std::chrono::steady_clock;

constexpr auto kConnectTimeout = std::chrono::seconds(5);
constexpr auto kStableConnection = std::chrono::seconds(1);

template <typename WsType>
tcp::socket& LowestSocket(WsType& ws) {
  return beast::get_lowest_layer(ws.next_layer()).socket();
}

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

std::string TrimLine(std::string_view text) {
  constexpr std::string_view kWhitespace = " \t\r\n";
  const std::size_t start = text.find_first_not_of(kWhitespace);
  if (start == std::string_view::npos) {
    return {};
  }
  const std::size_t end = text.find_last_not_of(kWhitespace);
  return std::string(text.substr(start, end - start + 1));
}

std::filesystem::path ResolveGitDir(const std::filesystem::path& repo_path) {
  std::error_code ec;
  const std::filesystem::path dot_git = repo_path / ".git";
  if (std::filesystem::is_directory(dot_git, ec)) {
    return dot_git;
  }
  if (std::filesystem::is_regular_file(dot_git, ec)) {
    std::ifstream file(dot_git);
    std::string line;
    if (std::getline(file, line)) {
      line = TrimLine(std::move(line));
      constexpr std::string_view kPrefix = "gitdir:";
      if (line.starts_with(kPrefix)) {
        const std::string relative = TrimLine(line.substr(kPrefix.size()));
        std::filesystem::path target(relative);
        if (target.is_relative()) {
          target = repo_path / target;
        }
        return target.lexically_normal();
      }
    }
  }
  return repo_path;
}

std::string DefaultBaseRefForRepo(const std::string& repo_path_text) {
  const std::filesystem::path repo_path(repo_path_text);
  const std::filesystem::path git_dir = ResolveGitDir(repo_path);
  std::ifstream file(git_dir / "HEAD");
  std::string line;
  if (!std::getline(file, line)) {
    return "HEAD";
  }
  line = TrimLine(std::move(line));
  constexpr std::string_view kRefPrefix = "ref:";
  if (line.starts_with(kRefPrefix)) {
    const std::string ref = TrimLine(line.substr(kRefPrefix.size()));
    constexpr std::string_view kHeadsPrefix = "refs/heads/";
    if (ref.starts_with(kHeadsPrefix)) {
      return ref.substr(kHeadsPrefix.size());
    }
    return ref;
  }
  return "HEAD";
}

}  // namespace

struct ConnectionResult {
  bool registered = false;
  bool once_drained = false;
};

class ConnectionControl {
 public:
  virtual ~ConnectionControl() = default;
  virtual void Wake() = 0;
  virtual void Stop() = 0;
  virtual asio::awaitable<ConnectionResult> Run() = 0;
  virtual void AttachSession(IngestServer::AttachRequest request,
                             IngestServer::AttachCompletion complete) = 0;
  virtual void SendAgentMessage(IngestServer::MessageRequest request,
                                IngestServer::MessageCompletion complete) = 0;
  virtual void FetchInbox(IngestServer::InboxFetchRequest request,
                          IngestServer::InboxFetchCompletion complete) = 0;
  virtual void AckInbox(IngestServer::InboxAckRequest request,
                        IngestServer::MessageCompletion complete) = 0;
  virtual void OnLocalSessionEvent(const std::string& session_id,
                                   const std::string& event_type) = 0;
};

template <typename Layer>
class Connection : public ConnectionControl,
                   public std::enable_shared_from_this<Connection<Layer>> {
 public:
  using WsType = websocket::stream<Layer>;

  Connection(WorkerRuntime::Executor executor, const WorkerConfig* config,
             Spool* spool, Spool* item_spool, bool once,
             std::shared_ptr<ssl::context> tls_context)
      : executor_(std::move(executor)),
        config_(config),
        spool_(spool),
        item_spool_(item_spool),
        once_(once),
        tls_context_(std::move(tls_context)),
        wake_timer_(executor_),
        reader_done_timer_(executor_) {}

  void Wake() override { wake_timer_.cancel(); }

  void Stop() override {
    if (closed_) {
      return;
    }
    closed_ = true;
    stop_requested_ = true;
    wake_timer_.cancel();
    CloseSocket();
  }

  void AttachSession(IngestServer::AttachRequest request,
                     IngestServer::AttachCompletion complete) override {
    auto weak_self = this->weak_from_this();
    asio::dispatch(
        executor_,
        [weak_self, request = std::move(request),
         complete = std::move(complete)]() mutable {
          auto self = weak_self.lock();
          if (self == nullptr) {
            if (complete) {
              complete(common::Result<protocol::TaskInfo>::Failure(
                  "connection_closed", "connection closed"));
            }
            return;
          }
          self->HandleAttachRequest(std::move(request),
                                    std::move(complete));
        });
  }

  void SendAgentMessage(IngestServer::MessageRequest request,
                        IngestServer::MessageCompletion complete) override {
    auto weak_self = this->weak_from_this();
    asio::dispatch(
        executor_,
        [weak_self, request = std::move(request),
         complete = std::move(complete)]() mutable {
          auto self = weak_self.lock();
          if (self == nullptr) {
            if (complete) {
              complete(common::Result<protocol::AgentMessage>::Failure(
                  "connection_closed", "connection closed"));
            }
            return;
          }
          self->HandleAgentMessageRequest(std::move(request),
                                          std::move(complete));
        });
  }

  void FetchInbox(IngestServer::InboxFetchRequest request,
                  IngestServer::InboxFetchCompletion complete) override {
    auto weak_self = this->weak_from_this();
    asio::dispatch(
        executor_,
        [weak_self, request = std::move(request),
         complete = std::move(complete)]() mutable {
          auto self = weak_self.lock();
          if (self == nullptr) {
            if (complete) {
              complete(common::Result<protocol::AgentInbox>::Failure(
                  "connection_closed", "connection closed"));
            }
            return;
          }
          self->HandleInboxFetchRequest(std::move(request),
                                        std::move(complete));
        });
  }

  void AckInbox(IngestServer::InboxAckRequest request,
                IngestServer::MessageCompletion complete) override {
    auto weak_self = this->weak_from_this();
    asio::dispatch(
        executor_,
        [weak_self, request = std::move(request),
         complete = std::move(complete)]() mutable {
          auto self = weak_self.lock();
          if (self == nullptr) {
            if (complete) {
              complete(common::Result<protocol::AgentMessage>::Failure(
                  "connection_closed", "connection closed"));
            }
            return;
          }
          self->HandleInboxAckRequest(std::move(request),
                                      std::move(complete));
        });
  }

  void OnLocalSessionEvent(const std::string& session_id,
                           const std::string& event_type) override {
    auto weak_self = this->weak_from_this();
    asio::dispatch(executor_, [weak_self, session_id, event_type]() {
      auto self = weak_self.lock();
      if (self != nullptr && self->task_runner_ != nullptr) {
        self->task_runner_->OnSessionEvent(session_id, event_type);
      }
    });
  }

  asio::awaitable<ConnectionResult> Run() override {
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

    auto self = this->shared_from_this();
    StartTaskRunner();
    StartManagedSessions();
    ReplayItemOutbox();
    asio::co_spawn(
        executor_,
        [self]() -> asio::awaitable<void> { co_await self->ReaderLoop(); },
        asio::detached);

    co_await SendLoop();

    closed_ = true;
    wake_timer_.cancel();
    CloseSocket();
    ShutdownManagedSessions();
    ShutdownTaskRunner();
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
  void CloseSocket() {
    if (ws_ == nullptr) {
      return;
    }
    tcp::socket& socket = LowestSocket(*ws_);
    ErrorCode ec;
    socket.shutdown(tcp::socket::shutdown_both, ec);
    socket.close(ec);
  }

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
    std::shared_ptr<WsType> ws;
    if constexpr (std::is_same_v<Layer, beast::tcp_stream>) {
      ws = std::make_shared<WsType>(std::move(stream));
    } else {
      if (tls_context_ == nullptr) {
        LOG(WARNING) << "worker missing TLS context for wss://";
        ErrorCode ec;
        stream.socket().close(ec);
        co_return false;
      }
      Layer tls(std::move(stream), *tls_context_);
      ErrorCode ip_ec;
      asio::ip::make_address(config_->hub_url.host, ip_ec);
      if (ip_ec && SSL_set_tlsext_host_name(
                       tls.native_handle(),
                       config_->hub_url.host.c_str()) != 1) {
        LOG(WARNING) << "worker failed to set TLS server name";
        ErrorCode ec;
        beast::get_lowest_layer(tls).socket().close(ec);
        co_return false;
      }
      beast::get_lowest_layer(tls).expires_after(kConnectTimeout);
      auto [tls_ec] = co_await tls.async_handshake(
          ssl::stream_base::client, asio::as_tuple(asio::use_awaitable));
      if (tls_ec) {
        if (!stop_requested_) {
          LOG(WARNING) << "worker TLS handshake failed: "
                       << tls_ec.message();
        }
        ErrorCode ec;
        beast::get_lowest_layer(tls).socket().close(ec);
        co_return false;
      }
      ws = std::make_shared<WsType>(std::move(tls));
    }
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
      LowestSocket(*ws_).close(ec);
      ws_.reset();
      co_return false;
    }
    beast::get_lowest_layer(ws_->next_layer()).expires_never();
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
    for (const auto& [repo_name, repo_path] : config_->repos) {
      protocol::RepositoryDescriptor descriptor;
      descriptor.name = repo_name;
      descriptor.default_base_ref = DefaultBaseRefForRepo(repo_path);
      hello.repositories.push_back(std::move(descriptor));
      const std::string repo_capability = "repo:" + repo_name;
      if (std::find(hello.capabilities.begin(), hello.capabilities.end(),
                    repo_capability) == hello.capabilities.end()) {
        hello.capabilities.push_back(repo_capability);
      }
    }
    for (const auto& [runtime_name, runtime_config] : config_->acp_runtimes) {
      (void)runtime_config;
      protocol::RuntimeDescriptor descriptor;
      descriptor.name = runtime_name;
      descriptor.protocol_version = protocol::kAcpProtocolVersion;
      descriptor.available = true;
      descriptor.adapter = std::string(protocol::kAdapterAcpManaged);
      descriptor.capabilities = protocol::DefaultSessionCapabilities(
          descriptor.adapter);
      descriptor.capabilities->resume_history = true;
      hello.runtimes.push_back(std::move(descriptor));
    }
    hello.resume_cursors = spool_->ResumeCursors();
    if (item_spool_ != nullptr) {
      hello.item_cursors = item_spool_->ResumeCursors();
    }
    const bool sent = co_await WriteFrameNow(protocol::BuildHello(hello));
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
        co_await WriteFrameNow(protocol::BuildError(
            "unsupported_version", "worker protocol version mismatch"));
        co_return false;
      }
      if (welcome.value().machine_id != config_->machine_id) {
        LOG(WARNING) << "worker rejected welcome for machine_id="
                     << welcome.value().machine_id;
        co_await WriteFrameNow(protocol::BuildError(
            "machine_mismatch", "welcome machine_id mismatch"));
        co_return false;
      }
      result->registered = true;
      registered_ = true;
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

  asio::awaitable<bool> WriteFrameNow(const std::string& text) {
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

  void StartTaskRunner() {
    if (once_ || config_ == nullptr) {
      return;
    }
    auto weak_self = this->weak_from_this();
    TaskRunner::Callbacks callbacks;
    callbacks.send_request =
        [weak_self](std::string frame, std::string correlation_id,
                    TaskRunner::RequestCompletion complete) {
          if (auto self = weak_self.lock()) {
            self->SendRequestFrame(std::move(frame),
                                   std::move(correlation_id),
                                   std::move(complete));
            return;
          }
          if (complete) {
            complete(common::Result<boost::json::object>::Failure(
                "connection_closed", "connection closed"));
          }
        };
    callbacks.wake = [weak_self]() {
      if (auto self = weak_self.lock()) {
        self->Wake();
      }
    };
    task_runner_ = std::make_shared<TaskRunner>(
        executor_, config_, spool_, std::move(callbacks));
    task_runner_->Start();
  }

  void ShutdownTaskRunner() {
    if (task_runner_ != nullptr) {
      task_runner_->Stop();
      task_runner_.reset();
    }
    write_queue_.clear();
    std::map<std::string, TaskRunner::RequestCompletion> pending =
        std::move(pending_requests_);
    pending_requests_.clear();
    for (auto& [correlation_id, completion] : pending) {
      (void)correlation_id;
      if (completion) {
        completion(common::Result<boost::json::object>::Failure(
            "connection_closed", "connection closed"));
      }
    }
  }

  void StartManagedSessions() {
    if (once_ || config_ == nullptr || item_spool_ == nullptr) {
      return;
    }
    auto weak_self = this->weak_from_this();
    ManagedSessionManager::Transport transport;
    transport.send_frame = [weak_self](std::string frame) {
      auto self = weak_self.lock();
      if (self == nullptr || self->closed_ || self->stop_requested_ ||
          self->ws_ == nullptr) {
        return;
      }
      self->QueueFrame(std::move(frame));
    };
    transport.send_request =
        [weak_self](std::string frame, std::string correlation_id,
                    ManagedSessionManager::RequestCompletion complete) {
          auto self = weak_self.lock();
          if (self == nullptr || self->closed_ || self->stop_requested_) {
            if (complete) {
              complete(common::Result<boost::json::object>::Failure(
                  "connection_closed", "connection closed"));
            }
            return;
          }
          self->SendRequestFrame(std::move(frame), std::move(correlation_id),
                                 std::move(complete));
        };
    managed_sessions_ = std::make_shared<ManagedSessionManager>(
        executor_, config_, item_spool_, std::move(transport));
  }

  void ReplayItemOutbox() {
    if (item_spool_ == nullptr) {
      return;
    }
    for (const SpoolEvent& event : item_spool_->Pending()) {
      if (event.event_type != "item_upsert" || !event.payload.is_object()) {
        continue;
      }
      auto parsed = protocol::ParseSessionItem(event.payload.as_object());
      if (!parsed.ok()) {
        LOG(WARNING) << "ignored malformed outbox item: session="
                     << event.session_id << " error=" << parsed.error();
        continue;
      }
      protocol::SessionItemUpsert upsert;
      upsert.session_id = event.session_id;
      upsert.outbox_seq = event.seq;
      upsert.item = std::move(parsed).TakeValue();
      QueueFrame(protocol::BuildSessionItemUpsert(upsert));
    }
  }

  void ShutdownManagedSessions() {
    if (managed_sessions_ != nullptr) {
      managed_sessions_->ShutdownNow();
      managed_sessions_.reset();
    }
  }

  void QueueFrame(std::string frame) {
    write_queue_.push_back(std::move(frame));
    wake_timer_.cancel();
  }

  void HandleAttachRequest(IngestServer::AttachRequest request,
                           IngestServer::AttachCompletion complete) {
    if (closed_ || stop_requested_ || !registered_ ||
        task_runner_ == nullptr || ws_ == nullptr) {
      if (complete) {
        complete(common::Result<protocol::TaskInfo>::Failure(
            "worker_offline", "worker is not connected to hub"));
      }
      return;
    }
    if (!task_runner_->ReserveAttach(request.session_id)) {
      if (complete) {
        complete(common::Result<protocol::TaskInfo>::Failure(
            "worker_busy", "worker is busy with another task"));
      }
      return;
    }
    protocol::AttachSessionRequest wire;
    wire.attach_code = std::move(request.attach_code);
    wire.session_id = std::move(request.session_id);
    wire.runtime = std::move(request.runtime);
    wire.label = std::move(request.label);
    const std::string session_id = wire.session_id;
    const std::string correlation_id =
        "attach-" + common::RandomHex(8);
    const std::string frame =
        protocol::BuildAttachSession(wire, correlation_id);
    auto weak_self = this->weak_from_this();
    SendRequestFrame(
        frame, correlation_id,
        [weak_self, session_id, complete = std::move(complete)](
            common::Result<json::object> response) mutable {
          auto self = weak_self.lock();
          if (self == nullptr) {
            if (complete) {
              complete(common::Result<protocol::TaskInfo>::Failure(
                  "connection_closed", "connection closed"));
            }
            return;
          }
          if (self->task_runner_ == nullptr) {
            if (complete) {
              complete(common::Result<protocol::TaskInfo>::Failure(
                  "connection_closed", "connection closed"));
            }
            return;
          }
          if (!response.ok()) {
            self->task_runner_->ReleaseAttachReservation(session_id);
            if (complete) {
              complete(common::Result<protocol::TaskInfo>::Failure(
                  response.error_code(), response.error()));
            }
            return;
          }
          auto parsed = protocol::ParseSessionAttached(response.value());
          if (!parsed.ok() || parsed.value().session_id != session_id) {
            self->task_runner_->ReleaseAttachReservation(session_id);
            if (complete) {
              complete(common::Result<protocol::TaskInfo>::Failure(
                  "invalid_worker_response",
                  parsed.ok() ? "session_attached session_id mismatch"
                              : parsed.error()));
            }
            return;
          }
          protocol::AttachSessionResult attached =
              std::move(parsed).TakeValue();
          if (!self->task_runner_->StartAttachedTask(attached.task,
                                                     session_id)) {
            self->task_runner_->ReleaseAttachReservation(session_id);
            if (complete) {
              complete(common::Result<protocol::TaskInfo>::Failure(
                  "worker_busy", "worker is busy with another task"));
            }
            return;
          }
          LOG(INFO) << "worker attached task: task_id=" << attached.task.id
                    << " session_id=" << session_id;
          if (complete) {
            complete(common::Result<protocol::TaskInfo>::Success(
                std::move(attached.task)));
          }
        });
  }

  void HandleAgentMessageRequest(IngestServer::MessageRequest request,
                                 IngestServer::MessageCompletion complete) {
    if (closed_ || stop_requested_ || !registered_ || ws_ == nullptr) {
      if (complete) {
        complete(common::Result<protocol::AgentMessage>::Failure(
            "worker_offline", "worker is not connected to hub"));
      }
      return;
    }
    protocol::AgentMessageSendRequest wire;
    wire.session_id = std::move(request.session_id);
    wire.target_machine_id = std::move(request.target_machine_id);
    wire.target_session_id = std::move(request.target_session_id);
    wire.body = std::move(request.body);
    const std::string correlation_id =
        "message-" + common::RandomHex(8);
    const std::string frame =
        protocol::BuildAgentMessageSend(wire, correlation_id);
    SendRequestFrame(
        frame, correlation_id,
        [complete = std::move(complete)](
            common::Result<json::object> response) mutable {
          if (!complete) {
            return;
          }
          if (!response.ok()) {
            complete(common::Result<protocol::AgentMessage>::Failure(
                response.error_code(), response.error()));
            return;
          }
          auto parsed = protocol::ParseAgentMessageFrame(response.value());
          if (!parsed.ok()) {
            complete(common::Result<protocol::AgentMessage>::Failure(
                "invalid_worker_response", parsed.error()));
            return;
          }
          complete(common::Result<protocol::AgentMessage>::Success(
              std::move(parsed).TakeValue()));
        });
  }

  void HandleInboxFetchRequest(IngestServer::InboxFetchRequest request,
                               IngestServer::InboxFetchCompletion complete) {
    if (closed_ || stop_requested_ || !registered_ || ws_ == nullptr) {
      if (complete) {
        complete(common::Result<protocol::AgentInbox>::Failure(
            "worker_offline", "worker is not connected to hub"));
      }
      return;
    }
    protocol::AgentInboxFetchRequest wire;
    wire.session_id = std::move(request.session_id);
    const std::string session_id = wire.session_id;
    const std::string correlation_id = "inbox-" + common::RandomHex(8);
    const std::string frame =
        protocol::BuildAgentInboxFetch(wire, correlation_id);
    SendRequestFrame(
        frame, correlation_id,
        [complete = std::move(complete), session_id](
            common::Result<json::object> response) mutable {
          if (!complete) {
            return;
          }
          if (!response.ok()) {
            complete(common::Result<protocol::AgentInbox>::Failure(
                response.error_code(), response.error()));
            return;
          }
          auto parsed = protocol::ParseAgentInbox(response.value());
          if (!parsed.ok()) {
            complete(common::Result<protocol::AgentInbox>::Failure(
                "invalid_worker_response", parsed.error()));
            return;
          }
          if (parsed.value().session_id != session_id) {
            complete(common::Result<protocol::AgentInbox>::Failure(
                "invalid_worker_response", "agent_inbox session_id mismatch"));
            return;
          }
          complete(common::Result<protocol::AgentInbox>::Success(
              std::move(parsed).TakeValue()));
        });
  }

  void HandleInboxAckRequest(IngestServer::InboxAckRequest request,
                             IngestServer::MessageCompletion complete) {
    if (closed_ || stop_requested_ || !registered_ || ws_ == nullptr) {
      if (complete) {
        complete(common::Result<protocol::AgentMessage>::Failure(
            "worker_offline", "worker is not connected to hub"));
      }
      return;
    }
    protocol::AgentMessageConsumeRequest wire;
    wire.session_id = std::move(request.session_id);
    wire.message_id = request.message_id;
    const std::int64_t message_id = wire.message_id;
    const std::string correlation_id = "consume-" + common::RandomHex(8);
    const std::string frame =
        protocol::BuildAgentMessageConsume(wire, correlation_id);
    SendRequestFrame(
        frame, correlation_id,
        [complete = std::move(complete), message_id](
            common::Result<json::object> response) mutable {
          if (!complete) {
            return;
          }
          if (!response.ok()) {
            complete(common::Result<protocol::AgentMessage>::Failure(
                response.error_code(), response.error()));
            return;
          }
          auto parsed = protocol::ParseAgentMessageFrame(response.value());
          if (!parsed.ok()) {
            complete(common::Result<protocol::AgentMessage>::Failure(
                "invalid_worker_response", parsed.error()));
            return;
          }
          if (parsed.value().id != message_id ||
              parsed.value().state != "consumed") {
            complete(common::Result<protocol::AgentMessage>::Failure(
                "invalid_worker_response",
                "agent_message_consumed response mismatch"));
            return;
          }
          complete(common::Result<protocol::AgentMessage>::Success(
              std::move(parsed).TakeValue()));
        });
  }

  void HandleCheckpointExportRequest(const json::object& object,
                                     std::string_view correlation_id) {
    auto parsed = protocol::ParseCheckpointExportRequest(object);
    if (!parsed.ok()) {
      QueueFrame(protocol::BuildCheckpointExportedError(
          "invalid_checkpoint_export", parsed.error(), correlation_id));
      return;
    }
    auto built =
        protocol::BuildNeutralCheckpoint(parsed.value(), config_->machine_id);
    if (!built.ok()) {
      QueueFrame(protocol::BuildCheckpointExportedError(
          "invalid_checkpoint_export", built.error(), correlation_id));
      return;
    }
    LOG(INFO) << "worker exported checkpoint: task_id="
              << parsed.value().task_id
              << " session_id=" << parsed.value().session_id
              << " events=" << parsed.value().events.size();
    QueueFrame(protocol::BuildCheckpointExported(
        built.value().checkpoint, built.value().dropped_fields_note,
        correlation_id));
  }

  void HandleCheckpointImportRequest(const json::object& object,
                                     std::string_view correlation_id) {
    auto parsed = protocol::ParseCheckpointImportRequest(object);
    if (!parsed.ok()) {
      QueueFrame(protocol::BuildCheckpointImportedError(
          "invalid_checkpoint_import", parsed.error(), correlation_id));
      return;
    }
    if (!parsed.value().checkpoint.is_object()) {
      QueueFrame(protocol::BuildCheckpointImportedError(
          "invalid_checkpoint", "checkpoint must be a JSON object",
          correlation_id));
      return;
    }
    auto validated = protocol::ValidateNeutralCheckpoint(
        parsed.value().checkpoint.as_object());
    if (!validated.ok()) {
      QueueFrame(protocol::BuildCheckpointImportedError(
          "invalid_checkpoint", validated.error(), correlation_id));
      return;
    }
    const std::string session_id =
        "handoff-" + config_->machine_id + "-" +
        std::to_string(parsed.value().checkpoint_id) + "-" +
        common::RandomHex(6);
    json::object payload;
    payload["checkpoint_id"] = parsed.value().checkpoint_id;
    payload["task_id"] = parsed.value().task_id;
    payload["source_machine"] = parsed.value().source_machine;
    payload["dropped_fields_note"] = validated.value().dropped_fields_note;
    payload["checkpoint"] = parsed.value().checkpoint;
    auto appended = spool_->Append(session_id, "session_imported",
                                   json::value(std::move(payload)));
    if (!appended.ok()) {
      QueueFrame(protocol::BuildCheckpointImportedError(
          "spool_error", appended.error(), correlation_id));
      return;
    }
    LOG(INFO) << "worker imported checkpoint: checkpoint_id="
              << parsed.value().checkpoint_id
              << " task_id=" << parsed.value().task_id
              << " session_id=" << session_id
              << " seq=" << appended.value().seq;
    QueueFrame(protocol::BuildCheckpointImported(
        session_id, validated.value().dropped_fields_note, correlation_id));
  }

  void HandleIncomingAgentMessage(const protocol::AgentMessage& message) {
    if (config_ == nullptr ||
        message.to_machine_id != config_->machine_id) {
      LOG(WARNING) << "worker ignored agent message for another machine: "
                   << "message_id=" << message.id
                   << " to_machine_id=" << message.to_machine_id;
      return;
    }
    for (const SpoolEvent& event : spool_->Pending()) {
      if (event.session_id != message.to_session_id ||
          event.event_type != "agent_message" ||
          !event.payload.is_object()) {
        continue;
      }
      const json::value* message_id =
          event.payload.as_object().if_contains("message_id");
      if (message_id == nullptr) {
        continue;
      }
      bool same = false;
      if (message_id->is_int64()) {
        same = message_id->get_int64() == message.id;
      } else if (message_id->is_uint64()) {
        same = message_id->get_uint64() ==
               static_cast<std::uint64_t>(message.id);
      }
      if (same) {
        LOG(INFO) << "worker skipped duplicate agent message: message_id="
                  << message.id;
        return;
      }
    }
    json::object payload;
    payload["message_id"] = message.id;
    payload["from_machine_id"] = message.from_machine_id;
    payload["from_session_id"] = message.from_session_id;
    payload["body"] = message.body;
    payload["created_at_ms"] = message.created_at_ms;
    auto appended = spool_->Append(message.to_session_id, "agent_message",
                                   json::value(std::move(payload)));
    if (!appended.ok()) {
      LOG(WARNING) << "worker failed to spool agent message: message_id="
                   << message.id << " error=" << appended.error();
      return;
    }
    LOG(INFO) << "worker spooled agent message: message_id=" << message.id
              << " session_id=" << message.to_session_id
              << " seq=" << appended.value().seq;
    Wake();
  }

  void SendRequestFrame(std::string frame, std::string correlation_id,
                        TaskRunner::RequestCompletion complete) {
    if (closed_ || stop_requested_) {
      if (complete) {
        complete(common::Result<boost::json::object>::Failure(
            "connection_closed", "connection closed"));
      }
      return;
    }
    if (pending_requests_.size() >= 256) {
      if (complete) {
        complete(common::Result<boost::json::object>::Failure(
            "too_many_requests", "too many outstanding hub requests"));
      }
      return;
    }
    pending_requests_[correlation_id] = std::move(complete);
    write_queue_.push_back(std::move(frame));
    wake_timer_.cancel();
  }

  asio::awaitable<void> SendLoop() {
    Clock::time_point next_heartbeat =
        Clock::now() +
        std::chrono::milliseconds(config_->heartbeat_interval_ms);
    while (!closed_ && !stop_requested_) {
      if (!write_queue_.empty()) {
        std::string frame = std::move(write_queue_.front());
        write_queue_.pop_front();
        if (!co_await WriteFrameNow(frame)) {
          break;
        }
        continue;
      }
      if (once_ && spool_->Pending().empty()) {
        once_drained_ = true;
        closed_ = true;
        break;
      }
      if (!once_) {
        const Clock::time_point now = Clock::now();
        if (now >= next_heartbeat) {
          if (!co_await WriteFrameNow(protocol::BuildHeartbeat())) {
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
        if (!co_await WriteFrameNow(protocol::BuildEvents(batch))) {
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
    std::string correlation_id;
    auto correlation = protocol::GetCorrelationId(object);
    if (correlation.ok()) {
      correlation_id = std::move(correlation).TakeValue();
    }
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
      if (error.value().code != "no_pending_task") {
        LOG(WARNING) << "hub reported error: code=" << error.value().code
                     << " message=" << error.value().message;
      }
      bool delivered = false;
      if (!correlation_id.empty()) {
        auto pending = pending_requests_.find(correlation_id);
        if (pending != pending_requests_.end()) {
          auto completion = std::move(pending->second);
          pending_requests_.erase(pending);
          delivered = true;
          if (completion) {
            completion(common::Result<boost::json::object>::Failure(
                error.value().code, error.value().message));
          }
        }
      }
      if (error.value().code == "machine_revoked" ||
          error.value().code == "token_revoked" ||
          error.value().code == "unsupported_version" ||
          error.value().code == "machine_mismatch") {
        closed_ = true;
      } else if (!delivered) {
        // The hub may have rejected a batch or heartbeat without closing the
        // socket; clear send state so unacknowledged events are retried.
        sent_seq_.clear();
        Wake();
      }
      return;
    }
    if (type == protocol::message_type::kTaskClaimed ||
        type == protocol::message_type::kTaskUpdated ||
        type == protocol::message_type::kLeaseGranted ||
        type == protocol::message_type::kLeaseRenewed ||
        type == protocol::message_type::kLeaseReleased ||
        type == protocol::message_type::kGatePending ||
        type == protocol::message_type::kSessionAttached ||
        type == protocol::message_type::kAgentMessageSent ||
        type == protocol::message_type::kAgentMessageConsumed ||
        type == protocol::message_type::kAgentInbox ||
        type == protocol::message_type::kManagedSessionCreated ||
        type == protocol::message_type::kManagedSessionPromptAccepted ||
        type == protocol::message_type::kManagedSessionCancelAccepted ||
        type == protocol::message_type::kManagedSessionClosed) {
      if (correlation_id.empty()) {
        LOG(WARNING) << "worker received response without correlation_id: type="
                     << type;
        return;
      }
      auto pending = pending_requests_.find(correlation_id);
      if (pending == pending_requests_.end()) {
        LOG(WARNING) << "worker received response for unknown correlation_id="
                     << correlation_id << " type=" << type;
        return;
      }
      auto completion = std::move(pending->second);
      pending_requests_.erase(pending);
      if (completion) {
        completion(common::Result<boost::json::object>::Success(object));
      }
      return;
    }
    if (type == protocol::message_type::kCheckpointExportRequest) {
      HandleCheckpointExportRequest(object, correlation_id);
      return;
    }
    if (type == protocol::message_type::kCheckpointImportRequest) {
      HandleCheckpointImportRequest(object, correlation_id);
      return;
    }
    if (type == protocol::message_type::kAgentMessage) {
      auto message = protocol::ParseAgentMessageFrame(object);
      if (!message.ok()) {
        LOG(WARNING) << "worker received invalid agent_message: "
                     << message.error();
        return;
      }
      HandleIncomingAgentMessage(message.value());
      return;
    }
    if (type == protocol::message_type::kLeaseRevoked) {
      auto lease = protocol::ParseLeaseRevoked(object);
      if (!lease.ok()) {
        LOG(WARNING) << "worker received invalid lease_revoked: "
                     << lease.error();
        return;
      }
      LOG(INFO) << "worker received lease_revoked: lease_id="
                << lease.value().id;
      if (task_runner_ != nullptr) {
        task_runner_->OnLeaseRevoked(lease.value());
      }
      return;
    }
    if (type == protocol::message_type::kGateDecision) {
      auto gate = protocol::ParseGateDecision(object);
      if (!gate.ok()) {
        LOG(WARNING) << "worker received invalid gate_decision: "
                     << gate.error();
        return;
      }
      LOG(INFO) << "worker received gate_decision: gate_id="
                << gate.value().id << " state=" << gate.value().state;
      if (task_runner_ != nullptr) {
        task_runner_->OnGateDecision(gate.value());
      }
      if (managed_sessions_ != nullptr) {
        managed_sessions_->OnGateDecision(gate.value());
      }
      return;
    }
    if (type == protocol::message_type::kSessionItemAck) {
      auto ack = protocol::ParseSessionItemAck(object);
      if (!ack.ok()) {
        LOG(WARNING) << "worker received invalid session_item_ack: "
                     << ack.error();
        return;
      }
      if (managed_sessions_ != nullptr) {
        managed_sessions_->OnItemAck(ack.value());
      }
      return;
    }
    if (type == protocol::message_type::kManagedSessionCreate) {
      auto request = protocol::ParseManagedSessionCreate(object);
      if (!request.ok()) {
        QueueFrame(protocol::BuildError("invalid_request", request.error(),
                                        correlation_id));
        return;
      }
      if (managed_sessions_ == nullptr) {
        QueueFrame(protocol::BuildError("worker_offline",
                                        "managed sessions require run mode",
                                        correlation_id));
        return;
      }
      auto weak_self = this->weak_from_this();
      const std::string reply_corr = correlation_id;
      managed_sessions_->CreateSession(
          request.value(),
          [weak_self, reply_corr](
              common::Result<protocol::ManagedSessionCreated> result) {
            auto self = weak_self.lock();
            if (self == nullptr) {
              return;
            }
            if (result.ok()) {
              self->QueueFrame(protocol::BuildManagedSessionCreated(
                  result.value(), reply_corr));
            } else {
              self->QueueFrame(protocol::BuildError(
                  result.error_code(), result.error(), reply_corr));
            }
          });
      return;
    }
    if (type == protocol::message_type::kManagedSessionPrompt) {
      auto request = protocol::ParseManagedSessionPrompt(object);
      if (!request.ok()) {
        QueueFrame(protocol::BuildError("invalid_request", request.error(),
                                        correlation_id));
        return;
      }
      if (managed_sessions_ == nullptr) {
        QueueFrame(protocol::BuildError("worker_offline",
                                        "managed sessions require run mode",
                                        correlation_id));
        return;
      }
      auto weak_self = this->weak_from_this();
      const std::string reply_corr = correlation_id;
      managed_sessions_->Prompt(
          request.value(),
          [weak_self, reply_corr](
              common::Result<protocol::ManagedSessionActionAccepted> result) {
            auto self = weak_self.lock();
            if (self == nullptr) {
              return;
            }
            if (result.ok()) {
              self->QueueFrame(protocol::BuildManagedSessionPromptAccepted(
                  result.value(), reply_corr));
            } else {
              self->QueueFrame(protocol::BuildError(
                  result.error_code(), result.error(), reply_corr));
            }
          });
      return;
    }
    if (type == protocol::message_type::kManagedSessionCancel) {
      auto request = protocol::ParseManagedSessionCancel(object);
      if (!request.ok()) {
        QueueFrame(protocol::BuildError("invalid_request", request.error(),
                                        correlation_id));
        return;
      }
      if (managed_sessions_ == nullptr) {
        QueueFrame(protocol::BuildError("worker_offline",
                                        "managed sessions require run mode",
                                        correlation_id));
        return;
      }
      auto weak_self = this->weak_from_this();
      const std::string reply_corr = correlation_id;
      managed_sessions_->Cancel(
          request.value(),
          [weak_self, reply_corr](
              common::Result<protocol::ManagedSessionActionAccepted> result) {
            auto self = weak_self.lock();
            if (self == nullptr) {
              return;
            }
            if (result.ok()) {
              self->QueueFrame(protocol::BuildManagedSessionCancelAccepted(
                  result.value(), reply_corr));
            } else {
              self->QueueFrame(protocol::BuildError(
                  result.error_code(), result.error(), reply_corr));
            }
          });
      return;
    }
    if (type == protocol::message_type::kManagedSessionClose) {
      auto request = protocol::ParseManagedSessionClose(object);
      if (!request.ok()) {
        QueueFrame(protocol::BuildError("invalid_request", request.error(),
                                        correlation_id));
        return;
      }
      if (managed_sessions_ == nullptr) {
        QueueFrame(protocol::BuildError("worker_offline",
                                        "managed sessions require run mode",
                                        correlation_id));
        return;
      }
      auto weak_self = this->weak_from_this();
      const std::string reply_corr = correlation_id;
      managed_sessions_->Close(
          request.value(),
          [weak_self, reply_corr](
              common::Result<protocol::ManagedSessionClosed> result) {
            auto self = weak_self.lock();
            if (self == nullptr) {
              return;
            }
            if (result.ok()) {
              self->QueueFrame(protocol::BuildManagedSessionClosed(
                  result.value(), reply_corr));
            } else {
              self->QueueFrame(protocol::BuildError(
                  result.error_code(), result.error(), reply_corr));
            }
          });
      return;
    }
    if (type == protocol::message_type::kWorkspaceList) {
      auto request = protocol::ParseWorkspaceList(object);
      if (!request.ok()) {
        QueueFrame(protocol::BuildError("invalid_request", request.error(),
                                        correlation_id));
        return;
      }
      if (config_ == nullptr) {
        QueueFrame(protocol::BuildError("workspace_not_ready",
                                        "worker configuration is unavailable",
                                        correlation_id));
        return;
      }
      protocol::WorkspaceListResult result =
          ListWorkspaceFiles(*config_, request.value());
      QueueFrame(
          protocol::BuildWorkspaceListed(result, correlation_id));
      return;
    }
    if (type == protocol::message_type::kWorkspaceRead) {
      auto request = protocol::ParseWorkspaceRead(object);
      if (!request.ok()) {
        QueueFrame(protocol::BuildError("invalid_request", request.error(),
                                        correlation_id));
        return;
      }
      if (config_ == nullptr) {
        QueueFrame(protocol::BuildError("workspace_not_ready",
                                        "worker configuration is unavailable",
                                        correlation_id));
        return;
      }
      protocol::WorkspaceReadResult result =
          ReadWorkspaceFile(*config_, request.value());
      QueueFrame(
          protocol::BuildWorkspaceReadResult(result, correlation_id));
      return;
    }
    if (type == protocol::message_type::kWorkspaceGitStatus) {
      auto request = protocol::ParseWorkspaceGitStatus(object);
      if (!request.ok()) {
        QueueFrame(protocol::BuildError("invalid_request", request.error(),
                                        correlation_id));
        return;
      }
      if (config_ == nullptr) {
        QueueFrame(protocol::BuildError("workspace_not_ready",
                                        "worker configuration is unavailable",
                                        correlation_id));
        return;
      }
      auto weak_self = this->weak_from_this();
      const std::string reply_corr = correlation_id;
      const std::string git_command = config_->git_command;
      asio::co_spawn(
          executor_,
          [weak_self, request = request.value(), reply_corr,
           git_command]() -> asio::awaitable<void> {
            auto self = weak_self.lock();
            if (self == nullptr || self->config_ == nullptr) {
              co_return;
            }
            WorkerConfig config = *self->config_;
            config.git_command = git_command;
            ProcessExecutor executor(self->executor_);
            auto result = co_await ReadWorkspaceGitStatus(
                &executor, config, request);
            if (self->closed_) {
              co_return;
            }
            self->QueueFrame(protocol::BuildWorkspaceGitStatusResult(
                result, reply_corr));
          },
          asio::detached);
      return;
    }
    if (type == protocol::message_type::kWorkspaceGitDiff) {
      auto request = protocol::ParseWorkspaceGitDiff(object);
      if (!request.ok()) {
        QueueFrame(protocol::BuildError("invalid_request", request.error(),
                                        correlation_id));
        return;
      }
      if (config_ == nullptr) {
        QueueFrame(protocol::BuildError("workspace_not_ready",
                                        "worker configuration is unavailable",
                                        correlation_id));
        return;
      }
      auto weak_self = this->weak_from_this();
      const std::string reply_corr = correlation_id;
      const std::string git_command = config_->git_command;
      asio::co_spawn(
          executor_,
          [weak_self, request = request.value(), reply_corr,
           git_command]() -> asio::awaitable<void> {
            auto self = weak_self.lock();
            if (self == nullptr || self->config_ == nullptr) {
              co_return;
            }
            WorkerConfig config = *self->config_;
            config.git_command = git_command;
            ProcessExecutor executor(self->executor_);
            auto result = co_await ReadWorkspaceGitDiff(
                &executor, config, request);
            if (self->closed_) {
              co_return;
            }
            self->QueueFrame(protocol::BuildWorkspaceGitDiffResult(
                result, reply_corr));
          },
          asio::detached);
      return;
    }
    if (type == protocol::message_type::kWorkspaceRemove) {
      auto request = protocol::ParseWorkspaceRemove(object);
      if (!request.ok()) {
        QueueFrame(protocol::BuildError("invalid_request", request.error(),
                                        correlation_id));
        return;
      }
      if (config_ == nullptr) {
        QueueFrame(protocol::BuildError("workspace_not_ready",
                                        "worker configuration is unavailable",
                                        correlation_id));
        return;
      }
      auto weak_self = this->weak_from_this();
      const std::string reply_corr = correlation_id;
      const std::string git_command = config_->git_command;
      asio::co_spawn(
          executor_,
          [weak_self, request = request.value(), reply_corr,
           git_command]() -> asio::awaitable<void> {
            auto self = weak_self.lock();
            if (self == nullptr || self->config_ == nullptr) {
              co_return;
            }
            WorkerConfig config = *self->config_;
            config.git_command = git_command;
            ProcessExecutor executor(self->executor_);
            auto result =
                co_await RemoveWorkspace(&executor, config, request);
            if (self->closed_) {
              co_return;
            }
            self->QueueFrame(protocol::BuildWorkspaceRemoved(
                result, reply_corr));
          },
          asio::detached);
      return;
    }
    if (type == protocol::message_type::kPiWebHistoryList) {
      auto request = protocol::ParsePiWebHistoryList(object);
      if (!request.ok()) {
        QueueFrame(protocol::BuildError("invalid_request", request.error(),
                                        correlation_id));
        return;
      }
      if (config_ == nullptr) {
        QueueFrame(protocol::BuildError("worker_offline",
                                        "worker configuration is unavailable",
                                        correlation_id));
        return;
      }
      QueueFrame(protocol::BuildPiWebHistoryListed(
          ListPiWebHistory(*config_, request.value()), correlation_id));
      return;
    }
    if (type == protocol::message_type::kPiWebHistoryRead) {
      auto request = protocol::ParsePiWebHistoryRead(object);
      if (!request.ok()) {
        QueueFrame(protocol::BuildError("invalid_request", request.error(),
                                        correlation_id));
        return;
      }
      if (config_ == nullptr) {
        QueueFrame(protocol::BuildError("worker_offline",
                                        "worker configuration is unavailable",
                                        correlation_id));
        return;
      }
      QueueFrame(protocol::BuildPiWebHistoryReadResult(
          ReadPiWebHistory(*config_, request.value()), correlation_id));
      return;
    }
    LOG(WARNING) << "worker received unsupported hub message type: " << type;
  }

  WorkerRuntime::Executor executor_;
  const WorkerConfig* config_;
  Spool* spool_;
  Spool* item_spool_;
  bool once_;
  std::shared_ptr<ssl::context> tls_context_;
  std::shared_ptr<WsType> ws_;
  asio::steady_timer wake_timer_;
  asio::steady_timer reader_done_timer_;
  std::map<std::string, std::int64_t> sent_seq_;
  std::deque<std::string> write_queue_;
  std::map<std::string, TaskRunner::RequestCompletion> pending_requests_;
  std::shared_ptr<TaskRunner> task_runner_;
  std::shared_ptr<ManagedSessionManager> managed_sessions_;
  bool closed_ = false;
  bool stop_requested_ = false;
  bool reader_done_ = false;
  bool once_drained_ = false;
  bool registered_ = false;
};

WorkerRuntime::WorkerRuntime(asio::io_context* io, WorkerConfig config)
    : config_(std::move(config)),
      strand_(asio::make_strand(io->get_executor())),
      spool_(config_.spool_path, config_.max_spool_bytes),
      item_spool_(config_.spool_path + ".items", config_.max_spool_bytes),
      backoff_timer_(strand_) {}

WorkerRuntime::~WorkerRuntime() {
  if (ingest_ != nullptr) {
    ingest_->Stop();
  }
  item_spool_.Close();
  spool_.Close();
}

WorkerRuntime::Executor WorkerRuntime::executor() const { return strand_; }

bool WorkerRuntime::Start(std::string* error) {
  if (started_) {
    return true;
  }
  if (config_.hub_url.secure) {
    auto context = std::make_shared<ssl::context>(ssl::context::tls_client);
    ErrorCode ec;
    context->set_options(ssl::context::default_workarounds |
                             ssl::context::no_sslv2 |
                             ssl::context::no_sslv3 |
                             ssl::context::no_tlsv1 |
                             ssl::context::no_tlsv1_1 |
                             ssl::context::single_dh_use,
                         ec);
    if (!ec) {
      context->set_verify_mode(ssl::verify_peer, ec);
    }
    if (!ec) {
      context->load_verify_file(config_.ca_bundle_path, ec);
    }
    if (!ec) {
      context->set_verify_callback(
          ssl::host_name_verification(config_.hub_url.host), ec);
    }
    if (ec) {
      if (error != nullptr) {
        *error = "failed to configure worker TLS: " + ec.message();
      }
      return false;
    }
    tls_context_ = std::move(context);
  }
  if (!spool_.Open(error)) {
    return false;
  }
  if (!item_spool_.Open(error)) {
    spool_.Close();
    return false;
  }
  if (config_.command == "run") {
    auto append = [this](std::string session_id, std::string event_type,
                         json::value payload) {
      auto appended =
          spool_.Append(std::move(session_id), std::move(event_type),
                        std::move(payload));
      if (appended.ok()) {
        if (auto connection = active_connection_.lock()) {
          connection->OnLocalSessionEvent(appended.value().session_id,
                                          appended.value().event_type);
        }
        WakeActiveConnection();
      }
      return appended;
    };
    auto attach = [this](IngestServer::AttachRequest request,
                         IngestServer::AttachCompletion complete) {
      if (auto connection = active_connection_.lock()) {
        connection->AttachSession(std::move(request), std::move(complete));
        return;
      }
      if (complete) {
        complete(common::Result<protocol::TaskInfo>::Failure(
            "worker_offline", "worker is not connected to hub"));
      }
    };
    auto message = [this](IngestServer::MessageRequest request,
                          IngestServer::MessageCompletion complete) {
      if (auto connection = active_connection_.lock()) {
        connection->SendAgentMessage(std::move(request),
                                     std::move(complete));
        return;
      }
      if (complete) {
        complete(common::Result<protocol::AgentMessage>::Failure(
            "worker_offline", "worker is not connected to hub"));
      }
    };
    auto inbox_fetch = [this](IngestServer::InboxFetchRequest request,
                              IngestServer::InboxFetchCompletion complete) {
      if (auto connection = active_connection_.lock()) {
        connection->FetchInbox(std::move(request), std::move(complete));
        return;
      }
      if (complete) {
        complete(common::Result<protocol::AgentInbox>::Failure(
            "worker_offline", "worker is not connected to hub"));
      }
    };
    auto inbox_ack = [this](IngestServer::InboxAckRequest request,
                            IngestServer::MessageCompletion complete) {
      if (auto connection = active_connection_.lock()) {
        connection->AckInbox(std::move(request), std::move(complete));
        return;
      }
      if (complete) {
        complete(common::Result<protocol::AgentMessage>::Failure(
            "worker_offline", "worker is not connected to hub"));
      }
    };
    ingest_ = std::make_unique<IngestServer>(
        strand_, config_.ingest_bind, config_.ingest_port,
        config_.ingest_token_hash, std::move(append), std::move(attach),
        std::move(message), std::move(inbox_fetch), std::move(inbox_ack));
    if (!ingest_->Start(error)) {
      ingest_.reset();
      item_spool_.Close();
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

std::shared_ptr<ConnectionControl> WorkerRuntime::CreateConnection(
    bool once) {
  using PlainLayer = beast::tcp_stream;
  using TlsLayer = ssl::stream<beast::tcp_stream>;
  if (config_.hub_url.secure) {
    return std::make_shared<Connection<TlsLayer>>(
        strand_, &config_, &spool_, &item_spool_, once, tls_context_);
  }
  return std::make_shared<Connection<PlainLayer>>(
      strand_, &config_, &spool_, &item_spool_, once, nullptr);
}

asio::awaitable<int> WorkerRuntime::RunOnce() {
  auto connection = CreateConnection(true);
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
    auto connection = CreateConnection(false);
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
