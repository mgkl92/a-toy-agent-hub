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
                           AppendCallback append)
    : executor_(std::move(executor)),
      bind_address_(std::move(bind_address)),
      port_(port),
      token_hash_(std::move(token_hash)),
      append_(std::move(append)),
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
  http::response<http::string_body> response = HandleRequest(request);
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

http::response<http::string_body> IngestServer::HandleRequest(
    const http::request<http::string_body>& request) {
  std::string_view target = request.target();
  const std::size_t query_pos = target.find('?');
  if (query_pos != std::string_view::npos) {
    target = target.substr(0, query_pos);
  }
  if (request.method() == http::verb::get && target == "/healthz") {
    if (!IsAuthorized(request)) {
      return MakeErrorResponse(http::status::unauthorized, "unauthorized",
                               "valid ingest bearer token required", request);
    }
    json::object body;
    body["status"] = "ok";
    return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                            request);
  }
  if (target != "/events") {
    return MakeErrorResponse(http::status::not_found, "not_found",
                             "unknown endpoint", request);
  }
  if (request.method() != http::verb::post) {
    return MakeErrorResponse(http::status::method_not_allowed,
                             "method_not_allowed", "POST required", request);
  }
  if (!IsAuthorized(request)) {
    return MakeErrorResponse(http::status::unauthorized, "unauthorized",
                             "valid ingest bearer token required", request);
  }
  auto parsed = protocol::ParseJson(request.body());
  if (!parsed.ok()) {
    return MakeErrorResponse(http::status::bad_request, "invalid_request",
                             parsed.error(), request);
  }
  json::value value = std::move(parsed).TakeValue();
  if (!value.is_object()) {
    return MakeErrorResponse(http::status::bad_request, "invalid_request",
                             "body must be a JSON object", request);
  }
  const json::object& object = value.as_object();
  const json::value* session_value = object.if_contains("session_id");
  const json::value* type_value = object.if_contains("event_type");
  if (session_value == nullptr || !session_value->is_string() ||
      session_value->as_string().empty() || type_value == nullptr ||
      !type_value->is_string() || type_value->as_string().empty()) {
    return MakeErrorResponse(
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
    return MakeErrorResponse(
        full ? http::status::insufficient_storage
             : http::status::internal_server_error,
        full ? "spool_full" : "spool_error", appended.error(), request);
  }
  const SpoolEvent& event = appended.value();
  json::object body;
  body["ok"] = true;
  body["session_id"] = event.session_id;
  body["seq"] = event.seq;
  return MakeJsonResponse(http::status::ok, json::value(std::move(body)),
                          request);
}

}  // namespace agent_hub::worker
