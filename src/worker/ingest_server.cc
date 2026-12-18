#include "worker/ingest_server.h"

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>
#include <boost/json/object.hpp>
#include <boost/system/error_code.hpp>
#include <glog/logging.h>

#include "common/http.h"
#include "protocol/messages.h"

namespace agent_hub::worker {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace json = boost::json;

using ErrorCode = boost::system::error_code;
using tcp = asio::ip::tcp;

constexpr std::uint64_t kMaxHeaderBytes = 8 * 1024;
constexpr std::uint64_t kMaxBodyBytes = 1024 * 1024;
constexpr auto kRequestTimeout = std::chrono::seconds(5);
constexpr auto kAttachRequestTimeout = std::chrono::seconds(10);

template <typename T>
struct RequestWaitState {
  bool done = false;
  common::Result<T> result;
  asio::steady_timer timer;

  explicit RequestWaitState(asio::any_io_executor executor)
      : timer(std::move(executor)) {}
};

using AttachWaitState = RequestWaitState<protocol::TaskInfo>;

http::status StatusForWorkerError(std::string_view code) {
  if (code == "worker_offline" || code == "connection_closed" ||
      code == "worker_busy" || code == "too_many_requests") {
    return http::status::service_unavailable;
  }
  if (code == "worker_timeout") {
    return http::status::gateway_timeout;
  }
  if (code == "invalid_worker_response") {
    return http::status::bad_gateway;
  }
  if (code == "store_error" || code.empty()) {
    return http::status::internal_server_error;
  }
  if (code == "machine_not_found" || code == "message_not_found") {
    return http::status::not_found;
  }
  if (code == "capability_missing" || code == "lease_conflict" ||
      code == "task_conflict" || code == "invalid_state") {
    return http::status::conflict;
  }
  return http::status::bad_request;
}

int HexDigit(char c) {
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

std::string DecodeQueryValue(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '+') {
      out.push_back(' ');
      continue;
    }
    if (c == '%' && i + 2 < text.size()) {
      const int high = HexDigit(text[i + 1]);
      const int low = HexDigit(text[i + 2]);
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

bool FindQueryParam(std::string_view query, std::string_view key,
                    std::string* out) {
  std::size_t start = 0;
  while (start <= query.size()) {
    const std::size_t amp = query.find('&', start);
    const std::string_view part =
        query.substr(start, amp == std::string_view::npos
                                ? std::string_view::npos
                                : amp - start);
    if (!part.empty()) {
      const std::size_t equals = part.find('=');
      const std::string name =
          DecodeQueryValue(part.substr(0, equals));
      if (name == key) {
        *out = equals == std::string_view::npos
                   ? std::string()
                   : DecodeQueryValue(part.substr(equals + 1));
        return true;
      }
    }
    if (amp == std::string_view::npos) {
      break;
    }
    start = amp + 1;
  }
  return false;
}

http::response<http::string_body> MakeJsonResponse(
    http::status status, const json::value& body,
    const http::request<http::string_body>& request) {
  return common::MakeJsonResponse(status, body, request, "agent-worker",
                                  false);
}

http::response<http::string_body> MakeErrorResponse(
    http::status status, std::string_view code, std::string_view message,
    const http::request<http::string_body>& request) {
  return common::MakeErrorResponse(status, code, message, request,
                                   "agent-worker", false);
}

}  // namespace

IngestServer::IngestServer(Executor executor, std::string bind_address,
                           std::uint16_t port,
                           common::Sha256Digest token_hash,
                           AppendCallback append, AttachCallback attach,
                           MessageCallback message,
                           InboxFetchCallback inbox_fetch,
                           InboxAckCallback inbox_ack)
    : executor_(std::move(executor)),
      bind_address_(std::move(bind_address)),
      port_(port),
      token_hash_(std::move(token_hash)),
      append_(std::move(append)),
      attach_(std::move(attach)),
      message_(std::move(message)),
      inbox_fetch_(std::move(inbox_fetch)),
      inbox_ack_(std::move(inbox_ack)),
      acceptor_(executor_) {}

IngestServer::~IngestServer() { Stop(); }

bool IngestServer::Start(std::string* error) {
  if (started_) {
    return true;
  }
  ErrorCode ec;
  const asio::ip::address address =
      asio::ip::make_address(bind_address_, ec);
  if (ec || !address.is_loopback()) {
    *error = "ingest bind address must be loopback";
    return false;
  }
  acceptor_.open(address.is_v6() ? tcp::v6() : tcp::v4(), ec);
  if (ec) {
    *error = "failed to open ingest listener: " + ec.message();
    return false;
  }
  acceptor_.set_option(asio::socket_base::reuse_address(true), ec);
  if (ec) {
    *error = "failed to configure ingest listener: " + ec.message();
    acceptor_.close();
    return false;
  }
  acceptor_.bind(tcp::endpoint(address, port_), ec);
  if (ec) {
    *error = "failed to bind ingest listener: " + ec.message();
    acceptor_.close();
    return false;
  }
  acceptor_.listen(asio::socket_base::max_listen_connections, ec);
  if (ec) {
    *error = "failed to listen on ingest endpoint: " + ec.message();
    acceptor_.close();
    return false;
  }
  started_ = true;
  LOG(INFO) << "worker event ingestion listening on " << bind_address_ << ":"
            << port_;
  asio::co_spawn(executor_, AcceptLoop(), asio::detached);
  return true;
}

void IngestServer::Stop() {
  if (!started_) {
    return;
  }
  started_ = false;
  ErrorCode ec;
  acceptor_.close(ec);
}

asio::awaitable<void> IngestServer::AcceptLoop() {
  for (;;) {
    auto [ec, socket] =
        co_await acceptor_.async_accept(asio::as_tuple(asio::use_awaitable));
    if (ec) {
      if (ec == asio::error::operation_aborted ||
          ec == asio::error::bad_descriptor) {
        co_return;
      }
      LOG(WARNING) << "ingest accept failed: " << ec.message();
      continue;
    }
    asio::co_spawn(executor_, HandleConnection(std::move(socket)),
                   asio::detached);
  }
}

asio::awaitable<void> IngestServer::HandleConnection(tcp::socket socket) {
  beast::tcp_stream stream(std::move(socket));
  beast::flat_buffer buffer;
  http::request_parser<http::string_body> parser;
  parser.body_limit(kMaxBodyBytes);
  parser.header_limit(kMaxHeaderBytes);
  stream.expires_after(kRequestTimeout);
  auto [read_ec, read_bytes] = co_await http::async_read(
      stream, buffer, parser, asio::as_tuple(asio::use_awaitable));
  (void)read_bytes;
  if (read_ec) {
    co_return;
  }
  http::request<http::string_body> request = parser.release();
  http::response<http::string_body> response = co_await HandleRequest(request);
  stream.expires_after(kRequestTimeout);
  auto [write_ec, written] = co_await http::async_write(
      stream, response, asio::as_tuple(asio::use_awaitable));
  (void)written;
  if (write_ec) {
    co_return;
  }
}

bool IngestServer::IsAuthorized(
    const http::request<http::string_body>& request) const {
  const std::string token = common::ExtractBearerToken(request);
  return !token.empty() &&
         common::Sha256Digest::Compute(token).ConstantTimeEquals(token_hash_);
}

asio::awaitable<http::response<http::string_body>>
IngestServer::HandleAttachRequest(
    const http::request<http::string_body>& request) {
  if (request.method() != http::verb::post) {
    co_return MakeErrorResponse(http::status::method_not_allowed,
                                "method_not_allowed", "POST required",
                                request);
  }
  if (!IsAuthorized(request)) {
    co_return MakeErrorResponse(http::status::unauthorized, "unauthorized",
                                "valid ingest bearer token required",
                                request);
  }
  auto parsed = protocol::ParseJson(request.body());
  if (!parsed.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                parsed.error(), request);
  }
  json::value value = std::move(parsed).TakeValue();
  if (!value.is_object()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "body must be a JSON object", request);
  }
  const json::object& object = value.as_object();
  auto attach_code = protocol::GetStringField(object, "attach_code");
  if (!attach_code.ok() || attach_code.value().empty()) {
    co_return MakeErrorResponse(
        http::status::bad_request, "invalid_request",
        "attach_code must be a non-empty string", request);
  }
  auto session_id = protocol::GetStringField(object, "session_id");
  if (!session_id.ok() || session_id.value().empty()) {
    co_return MakeErrorResponse(
        http::status::bad_request, "invalid_request",
        "session_id must be a non-empty string", request);
  }
  AttachRequest attach_request;
  attach_request.attach_code = std::move(attach_code).TakeValue();
  attach_request.session_id = std::move(session_id).TakeValue();
  const auto read_optional = [&](std::string_view key,
                                 std::string* out) -> bool {
    const json::value* field = object.if_contains(key);
    if (field == nullptr) {
      return true;
    }
    if (!field->is_string()) {
      return false;
    }
    *out = std::string(field->as_string());
    return true;
  };
  if (!read_optional("runtime", &attach_request.runtime) ||
      !read_optional("label", &attach_request.label)) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "runtime and label must be strings",
                                request);
  }
  if (!attach_) {
    co_return MakeErrorResponse(http::status::service_unavailable,
                                "worker_offline",
                                "attach is unavailable on this worker",
                                request);
  }
  auto waiter = std::make_shared<AttachWaitState>(executor_);
  attach_(std::move(attach_request),
          [waiter](common::Result<protocol::TaskInfo> result) {
            if (waiter->done) {
              return;
            }
            waiter->done = true;
            waiter->result = std::move(result);
            waiter->timer.cancel();
          });
  if (!waiter->done) {
    waiter->timer.expires_after(kAttachRequestTimeout);
    co_await waiter->timer.async_wait(asio::as_tuple(asio::use_awaitable));
    if (!waiter->done) {
      waiter->done = true;
      co_return MakeErrorResponse(
          http::status::gateway_timeout, "worker_timeout",
          "timed out waiting for hub attach response", request);
    }
  }
  if (!waiter->result.ok()) {
    const std::string& code = waiter->result.error_code();
    co_return MakeErrorResponse(StatusForWorkerError(code),
                                code.empty() ? "store_error" : code,
                                waiter->result.error(), request);
  }
  const protocol::TaskInfo& task = waiter->result.value();
  json::object body;
  body["ok"] = true;
  body["task_id"] = task.id;
  body["session_id"] = task.owner_session;
  body["machine_id"] = task.owner_machine;
  body["branch"] = task.branch;
  body["state"] = task.state;
  body["execution_mode"] = task.execution_mode;
  co_return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                             request);
}

asio::awaitable<http::response<http::string_body>>
IngestServer::HandleMessageRequest(
    const http::request<http::string_body>& request) {
  if (request.method() != http::verb::post) {
    co_return MakeErrorResponse(http::status::method_not_allowed,
                                "method_not_allowed", "POST required",
                                request);
  }
  if (!IsAuthorized(request)) {
    co_return MakeErrorResponse(http::status::unauthorized, "unauthorized",
                                "valid ingest bearer token required",
                                request);
  }
  auto parsed = protocol::ParseJson(request.body());
  if (!parsed.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                parsed.error(), request);
  }
  json::value value = std::move(parsed).TakeValue();
  if (!value.is_object()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "body must be a JSON object", request);
  }
  auto parsed_request =
      protocol::ParseAgentMessageSend(value.as_object());
  if (!parsed_request.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                parsed_request.error(), request);
  }
  if (!message_) {
    co_return MakeErrorResponse(http::status::service_unavailable,
                                "worker_offline",
                                "agent messaging is unavailable on this worker",
                                request);
  }
  protocol::AgentMessageSendRequest wire =
      std::move(parsed_request).TakeValue();
  MessageRequest message_request;
  message_request.session_id = std::move(wire.session_id);
  message_request.target_machine_id = std::move(wire.target_machine_id);
  message_request.target_session_id = std::move(wire.target_session_id);
  message_request.body = std::move(wire.body);
  auto waiter =
      std::make_shared<RequestWaitState<protocol::AgentMessage>>(executor_);
  message_(std::move(message_request),
           [waiter](common::Result<protocol::AgentMessage> result) {
             if (waiter->done) {
               return;
             }
             waiter->done = true;
             waiter->result = std::move(result);
             waiter->timer.cancel();
           });
  if (!waiter->done) {
    waiter->timer.expires_after(kAttachRequestTimeout);
    co_await waiter->timer.async_wait(asio::as_tuple(asio::use_awaitable));
    if (!waiter->done) {
      waiter->done = true;
      co_return MakeErrorResponse(
          http::status::gateway_timeout, "worker_timeout",
          "timed out waiting for hub agent message response", request);
    }
  }
  if (!waiter->result.ok()) {
    const std::string& code = waiter->result.error_code();
    co_return MakeErrorResponse(StatusForWorkerError(code),
                                code.empty() ? "store_error" : code,
                                waiter->result.error(), request);
  }
  json::object body;
  body["ok"] = true;
  body["message"] =
      protocol::AgentMessageToJson(waiter->result.value());
  co_return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                             request);
}

asio::awaitable<http::response<http::string_body>>
IngestServer::HandleInboxRequest(
    const http::request<http::string_body>& request, std::string_view query) {
  if (request.method() != http::verb::get) {
    co_return MakeErrorResponse(http::status::method_not_allowed,
                                "method_not_allowed", "GET required",
                                request);
  }
  if (!IsAuthorized(request)) {
    co_return MakeErrorResponse(http::status::unauthorized, "unauthorized",
                                "valid ingest bearer token required",
                                request);
  }
  std::string session_id;
  if (!FindQueryParam(query, "session_id", &session_id) ||
      session_id.empty()) {
    co_return MakeErrorResponse(
        http::status::bad_request, "invalid_request",
        "session_id query parameter is required", request);
  }
  if (!inbox_fetch_) {
    co_return MakeErrorResponse(http::status::service_unavailable,
                                "worker_offline",
                                "agent inbox is unavailable on this worker",
                                request);
  }
  InboxFetchRequest fetch_request;
  fetch_request.session_id = session_id;
  auto waiter =
      std::make_shared<RequestWaitState<protocol::AgentInbox>>(executor_);
  inbox_fetch_(
      std::move(fetch_request),
      [waiter](common::Result<protocol::AgentInbox> result) {
        if (waiter->done) {
          return;
        }
        waiter->done = true;
        waiter->result = std::move(result);
        waiter->timer.cancel();
      });
  if (!waiter->done) {
    waiter->timer.expires_after(kAttachRequestTimeout);
    co_await waiter->timer.async_wait(asio::as_tuple(asio::use_awaitable));
    if (!waiter->done) {
      waiter->done = true;
      co_return MakeErrorResponse(
          http::status::gateway_timeout, "worker_timeout",
          "timed out waiting for hub inbox response", request);
    }
  }
  if (!waiter->result.ok()) {
    const std::string& code = waiter->result.error_code();
    co_return MakeErrorResponse(StatusForWorkerError(code),
                                code.empty() ? "store_error" : code,
                                waiter->result.error(), request);
  }
  const protocol::AgentInbox& inbox = waiter->result.value();
  json::object body;
  body["ok"] = true;
  body["session_id"] = inbox.session_id;
  json::array messages;
  for (const protocol::AgentMessage& message : inbox.messages) {
    messages.push_back(
        json::value(protocol::AgentMessageToJson(message)));
  }
  body["messages"] = std::move(messages);
  co_return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                             request);
}

asio::awaitable<http::response<http::string_body>>
IngestServer::HandleInboxAckRequest(
    const http::request<http::string_body>& request) {
  if (request.method() != http::verb::post) {
    co_return MakeErrorResponse(http::status::method_not_allowed,
                                "method_not_allowed", "POST required",
                                request);
  }
  if (!IsAuthorized(request)) {
    co_return MakeErrorResponse(http::status::unauthorized, "unauthorized",
                                "valid ingest bearer token required",
                                request);
  }
  auto parsed = protocol::ParseJson(request.body());
  if (!parsed.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                parsed.error(), request);
  }
  json::value value = std::move(parsed).TakeValue();
  if (!value.is_object()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "body must be a JSON object", request);
  }
  const json::object& object = value.as_object();
  auto session_id = protocol::GetStringField(object, "session_id");
  if (!session_id.ok() || session_id.value().empty()) {
    co_return MakeErrorResponse(
        http::status::bad_request, "invalid_request",
        "session_id must be a non-empty string", request);
  }
  auto message_id = protocol::GetInt64Field(object, "message_id");
  if (!message_id.ok() || message_id.value() < 1) {
    co_return MakeErrorResponse(
        http::status::bad_request, "invalid_request",
        "message_id must be a positive integer", request);
  }
  if (!inbox_ack_) {
    co_return MakeErrorResponse(http::status::service_unavailable,
                                "worker_offline",
                                "agent inbox is unavailable on this worker",
                                request);
  }
  InboxAckRequest ack_request;
  ack_request.session_id = std::move(session_id).TakeValue();
  ack_request.message_id = message_id.value();
  auto waiter =
      std::make_shared<RequestWaitState<protocol::AgentMessage>>(executor_);
  inbox_ack_(
      std::move(ack_request),
      [waiter](common::Result<protocol::AgentMessage> result) {
        if (waiter->done) {
          return;
        }
        waiter->done = true;
        waiter->result = std::move(result);
        waiter->timer.cancel();
      });
  if (!waiter->done) {
    waiter->timer.expires_after(kAttachRequestTimeout);
    co_await waiter->timer.async_wait(asio::as_tuple(asio::use_awaitable));
    if (!waiter->done) {
      waiter->done = true;
      co_return MakeErrorResponse(
          http::status::gateway_timeout, "worker_timeout",
          "timed out waiting for hub inbox ack response", request);
    }
  }
  if (!waiter->result.ok()) {
    const std::string& code = waiter->result.error_code();
    co_return MakeErrorResponse(StatusForWorkerError(code),
                                code.empty() ? "store_error" : code,
                                waiter->result.error(), request);
  }
  json::object body;
  body["ok"] = true;
  body["message"] =
      protocol::AgentMessageToJson(waiter->result.value());
  co_return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                             request);
}

asio::awaitable<http::response<http::string_body>>
IngestServer::HandleRequest(
    const http::request<http::string_body>& request) {
  const std::string_view raw_target = request.target();
  const std::size_t query_pos = raw_target.find('?');
  const std::string_view target =
      query_pos == std::string_view::npos
          ? raw_target
          : raw_target.substr(0, query_pos);
  const std::string_view query =
      query_pos == std::string_view::npos
          ? std::string_view()
          : raw_target.substr(query_pos + 1);
  if (target == "/attach") {
    co_return co_await HandleAttachRequest(request);
  }
  if (target == "/messages") {
    co_return co_await HandleMessageRequest(request);
  }
  if (target == "/inbox") {
    co_return co_await HandleInboxRequest(request, query);
  }
  if (target == "/inbox/ack") {
    co_return co_await HandleInboxAckRequest(request);
  }
  if (request.method() == http::verb::get && target == "/healthz") {
    if (!IsAuthorized(request)) {
      co_return MakeErrorResponse(http::status::unauthorized, "unauthorized",
                                  "valid ingest bearer token required",
                                  request);
    }
    json::object body;
    body["status"] = "ok";
    co_return MakeJsonResponse(http::status::ok,
                               json::value(std::move(body)), request);
  }
  if (target != "/events") {
    co_return MakeErrorResponse(http::status::not_found, "not_found",
                                "unknown endpoint", request);
  }
  if (request.method() != http::verb::post) {
    co_return MakeErrorResponse(http::status::method_not_allowed,
                                "method_not_allowed", "POST required",
                                request);
  }
  if (!IsAuthorized(request)) {
    co_return MakeErrorResponse(http::status::unauthorized, "unauthorized",
                                "valid ingest bearer token required",
                                request);
  }
  auto parsed = protocol::ParseJson(request.body());
  if (!parsed.ok()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                parsed.error(), request);
  }
  json::value value = std::move(parsed).TakeValue();
  if (!value.is_object()) {
    co_return MakeErrorResponse(http::status::bad_request, "invalid_request",
                                "body must be a JSON object", request);
  }
  const json::object& object = value.as_object();
  const json::value* session_value = object.if_contains("session_id");
  const json::value* type_value = object.if_contains("event_type");
  if (session_value == nullptr || !session_value->is_string() ||
      session_value->as_string().empty() || type_value == nullptr ||
      !type_value->is_string() || type_value->as_string().empty()) {
    co_return MakeErrorResponse(
        http::status::bad_request, "invalid_request",
        "session_id and event_type must be non-empty strings", request);
  }
  json::value payload;
  const json::value* payload_value = object.if_contains("payload");
  if (payload_value != nullptr) {
    payload = *payload_value;
  }
  auto appended = append_(std::string(session_value->as_string()),
                          std::string(type_value->as_string()),
                          std::move(payload));
  if (!appended.ok()) {
    const bool full = appended.error() == kSpoolFullError;
    co_return MakeErrorResponse(
        full ? http::status::insufficient_storage
             : http::status::internal_server_error,
        full ? "spool_full" : "spool_error", appended.error(), request);
  }
  const SpoolEvent& event = appended.value();
  json::object body;
  body["ok"] = true;
  body["session_id"] = event.session_id;
  body["seq"] = event.seq;
  co_return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                             request);
}

}  // namespace agent_hub::worker
