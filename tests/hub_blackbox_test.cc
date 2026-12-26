#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>
#include <boost/system/error_code.hpp>
#include <sqlite3.h>

#include "common/crypto.h"
#include "common/version.h"
#include "protocol/messages.h"
#include "support.h"

namespace {

using agent_hub::tests::ChildProcess;
using agent_hub::tests::HttpRequest;
using agent_hub::tests::HttpResponse;
using agent_hub::tests::HttpsRequest;
using agent_hub::tests::PickFreePort;
using agent_hub::tests::ReadFileOrEmpty;
using agent_hub::tests::TestTlsFiles;
using agent_hub::tests::WaitForHealth;
using agent_hub::tests::WaitForTlsHealth;
using agent_hub::tests::WriteTestTlsFiles;
using agent_hub::tests::WsClient;
namespace protocol = agent_hub::protocol;
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace json = boost::json;
using ErrorCode = boost::system::error_code;
using TcpSocket = asio::ip::tcp::socket;
using TcpAcceptor = asio::ip::tcp::acceptor;

constexpr char kOperatorToken[] = "test-operator-token";
constexpr char kWorkerTokenA[] = "worker-token-a";
constexpr char kWorkerTokenB[] = "worker-token-b";
constexpr char kIngestToken[] = "test-ingest-token";

std::string ExtractCookieValue(const std::string& set_cookie) {
  constexpr std::string_view kPrefix = "agent_hub_session=";
  const std::size_t pos = set_cookie.find(kPrefix);
  if (pos == std::string::npos) {
    return {};
  }
  const std::size_t start = pos + kPrefix.size();
  const std::size_t end = set_cookie.find(';', start);
  return set_cookie.substr(start, end == std::string::npos ? end : end - start);
}

std::string MakeHelloWithCapabilities(
    const std::string& machine_id,
    const std::vector<std::string>& capability_list, int protocol_version = 2,
    const std::string& correlation_id = {}) {
  boost::json::object object;
  object["type"] = "hello";
  object["protocol_version"] = protocol_version;
  object["machine_id"] = machine_id;
  object["hostname"] = "test-host";
  object["os"] = "linux";
  object["arch"] = "x64";
  object["worker_version"] = "0.1.0";
  boost::json::array capabilities;
  for (const std::string& capability : capability_list) {
    capabilities.push_back(boost::json::value(std::string_view(capability)));
  }
  object["capabilities"] = std::move(capabilities);
  if (!correlation_id.empty()) {
    object["correlation_id"] = correlation_id;
  }
  return protocol::SerializeJson(object);
}

std::string MakeHello(const std::string& machine_id, int protocol_version = 2,
                      const std::string& correlation_id = {}) {
  return MakeHelloWithCapabilities(
      machine_id, {"os:linux", "shell:bash"}, protocol_version, correlation_id);
}

std::string MakeEvents(
    const std::string& session_id,
    std::initializer_list<std::pair<std::int64_t, std::string>> items,
    const std::string& correlation_id = {}) {
  boost::json::object object;
  object["type"] = "events";
  boost::json::array events;
  for (const auto& item : items) {
    boost::json::object event;
    event["session_id"] = session_id;
    event["seq"] = item.first;
    event["event_type"] = item.second;
    boost::json::object payload;
    payload["note"] = "test";
    event["payload"] = std::move(payload);
    events.push_back(std::move(event));
  }
  object["events"] = std::move(events);
  if (!correlation_id.empty()) {
    object["correlation_id"] = correlation_id;
  }
  return protocol::SerializeJson(object);
}

std::string MakeEventsWithNotes(
    const std::string& session_id,
    std::initializer_list<std::tuple<std::int64_t, std::string, std::string>>
        items) {
  boost::json::object object;
  object["type"] = "events";
  boost::json::array events;
  for (const auto& item : items) {
    boost::json::object event;
    event["session_id"] = session_id;
    event["seq"] = std::get<0>(item);
    event["event_type"] = std::get<1>(item);
    boost::json::object payload;
    payload["note"] = std::get<2>(item);
    event["payload"] = std::move(payload);
    events.push_back(std::move(event));
  }
  object["events"] = std::move(events);
  return protocol::SerializeJson(object);
}

std::string MakeEventFrame(const std::string& session_id,
                           std::int64_t seq,
                           const std::string& event_type,
                           const boost::json::object& payload) {
  boost::json::object event;
  event["session_id"] = session_id;
  event["seq"] = seq;
  event["event_type"] = event_type;
  event["payload"] = payload;
  boost::json::array events;
  events.push_back(std::move(event));
  boost::json::object object;
  object["type"] = "events";
  object["events"] = std::move(events);
  return protocol::SerializeJson(object);
}

std::string MakeLargeEvents(const std::string& session_id,
                            std::int64_t first_seq, std::size_t count,
                            std::size_t payload_bytes) {
  boost::json::object object;
  object["type"] = "events";
  boost::json::array events;
  const std::string text(payload_bytes, 'x');
  for (std::size_t i = 0; i < count; ++i) {
    boost::json::object event;
    event["session_id"] = session_id;
    event["seq"] = first_seq + static_cast<std::int64_t>(i);
    event["event_type"] = "tool_output";
    boost::json::object payload;
    payload["text"] = text;
    event["payload"] = std::move(payload);
    events.push_back(std::move(event));
  }
  object["events"] = std::move(events);
  return protocol::SerializeJson(object);
}

boost::json::object ParseObject(const std::string& text) {
  auto parsed = protocol::ParseJson(text);
  EXPECT_TRUE(parsed.ok()) << parsed.error() << " text=" << text;
  if (!parsed.ok()) {
    return {};
  }
  boost::json::value value = std::move(parsed).TakeValue();
  if (!value.is_object()) {
    ADD_FAILURE() << "expected JSON object: " << text;
    return {};
  }
  return std::move(value.as_object());
}

boost::json::array ParseArray(const std::string& text) {
  auto parsed = protocol::ParseJson(text);
  EXPECT_TRUE(parsed.ok()) << parsed.error() << " text=" << text;
  if (!parsed.ok()) {
    return {};
  }
  boost::json::value value = std::move(parsed).TakeValue();
  if (!value.is_array()) {
    ADD_FAILURE() << "expected JSON array: " << text;
    return {};
  }
  return std::move(value.as_array());
}

std::string StringField(const boost::json::object& object,
                        std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_string()) {
    ADD_FAILURE() << "missing string field: " << key;
    return {};
  }
  return std::string(value->as_string());
}

std::int64_t IntField(const boost::json::object& object,
                      std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_int64()) {
    ADD_FAILURE() << "missing integer field: " << key;
    return 0;
  }
  return value->get_int64();
}

bool BoolField(const boost::json::object& object, std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_bool()) {
    ADD_FAILURE() << "missing bool field: " << key;
    return false;
  }
  return value->get_bool();
}

boost::json::object ObjectField(const boost::json::object& object,
                                std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_object()) {
    ADD_FAILURE() << "missing object field: " << key;
    return {};
  }
  return value->as_object();
}

boost::json::array ArrayField(const boost::json::object& object,
                              std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_array()) {
    ADD_FAILURE() << "missing array field: " << key;
    return {};
  }
  return value->get_array();
}

std::string WithCorrelation(boost::json::object object,
                            std::string_view correlation_id) {
  if (!correlation_id.empty()) {
    object["correlation_id"] = correlation_id;
  }
  return protocol::SerializeJson(object);
}

std::string ClaimTaskFrame(std::int64_t task_id,
                           const std::string& session_id = {},
                           const std::string& correlation_id = {}) {
  boost::json::object object;
  object["type"] = "task_claim";
  object["task_id"] = task_id;
  if (!session_id.empty()) {
    object["session_id"] = session_id;
  }
  return WithCorrelation(std::move(object), correlation_id);
}

std::string UpdateTaskFrame(std::int64_t task_id, const std::string& state,
                            const std::string& session_id = {},
                            const std::string& correlation_id = {}) {
  boost::json::object object;
  object["type"] = "task_update";
  object["task_id"] = task_id;
  object["state"] = state;
  if (!session_id.empty()) {
    object["session_id"] = session_id;
  }
  return WithCorrelation(std::move(object), correlation_id);
}

std::string AcquireLeaseFrame(std::int64_t task_id, const std::string& repo,
                              const std::string& path_glob,
                              std::int64_t ttl_ms,
                              const std::string& session_id = {},
                              const std::string& correlation_id = {}) {
  boost::json::object object;
  object["type"] = "lease_acquire";
  object["task_id"] = task_id;
  object["repo"] = repo;
  object["path_glob"] = path_glob;
  object["ttl_ms"] = ttl_ms;
  if (!session_id.empty()) {
    object["session_id"] = session_id;
  }
  return WithCorrelation(std::move(object), correlation_id);
}

std::string RenewLeaseFrame(std::int64_t lease_id, std::int64_t ttl_ms,
                            const std::string& correlation_id = {}) {
  boost::json::object object;
  object["type"] = "lease_renew";
  object["lease_id"] = lease_id;
  object["ttl_ms"] = ttl_ms;
  return WithCorrelation(std::move(object), correlation_id);
}

std::string ReleaseLeaseFrame(std::int64_t lease_id,
                              const std::string& correlation_id = {}) {
  boost::json::object object;
  object["type"] = "lease_release";
  object["lease_id"] = lease_id;
  return WithCorrelation(std::move(object), correlation_id);
}

std::string GateRequestFrame(std::int64_t task_id,
                             const std::string& session_id,
                             const boost::json::object& operation,
                             const std::string& risk_reason,
                             const std::string& correlation_id = {}) {
  boost::json::object object;
  object["type"] = "gate_request";
  object["task_id"] = task_id;
  if (!session_id.empty()) {
    object["session_id"] = session_id;
  }
  object["operation"] = operation;
  object["risk_reason"] = risk_reason;
  return WithCorrelation(std::move(object), correlation_id);
}

bool RequestJson(WsClient* client, const std::string& frame,
                 boost::json::object* out) {
  if (!client->Send(frame)) {
    return false;
  }
  std::string response;
  if (!client->Recv(&response)) {
    return false;
  }
  auto parsed = protocol::ParseJson(response);
  if (!parsed.ok()) {
    return false;
  }
  boost::json::value value = std::move(parsed).TakeValue();
  if (!value.is_object()) {
    return false;
  }
  *out = std::move(value.as_object());
  return true;
}

bool RecvNotifications(WsClient* client,
                       const std::vector<std::string>& expected_types,
                       std::vector<boost::json::object>* out) {
  std::vector<bool> seen(expected_types.size(), false);
  std::size_t remaining = expected_types.size();
  for (int attempt = 0; attempt < 12 && remaining > 0; ++attempt) {
    std::string frame;
    if (!client->Recv(&frame)) {
      return false;
    }
    auto parsed = protocol::ParseJson(frame);
    if (!parsed.ok()) {
      return false;
    }
    boost::json::value value = std::move(parsed).TakeValue();
    if (!value.is_object()) {
      return false;
    }
    boost::json::object object = std::move(value.as_object());
    const boost::json::value* type_value = object.if_contains("type");
    if (type_value == nullptr || !type_value->is_string()) {
      return false;
    }
    const std::string_view type = type_value->as_string();
    bool matched = false;
    for (std::size_t i = 0; i < expected_types.size(); ++i) {
      if (!seen[i] && expected_types[i] == type) {
        seen[i] = true;
        --remaining;
        matched = true;
        break;
      }
    }
    if (!matched) {
      return false;
    }
    out->push_back(std::move(object));
  }
  return remaining == 0;
}

bool RecvNotificationOfType(WsClient* client, std::string_view type,
                            boost::json::object* out) {
  for (int attempt = 0; attempt < 12; ++attempt) {
    std::string frame;
    if (!client->Recv(&frame)) {
      return false;
    }
    auto parsed = protocol::ParseJson(frame);
    if (!parsed.ok()) {
      return false;
    }
    boost::json::value value = std::move(parsed).TakeValue();
    if (!value.is_object()) {
      return false;
    }
    boost::json::object object = std::move(value.as_object());
    const boost::json::value* type_value = object.if_contains("type");
    if (type_value != nullptr && type_value->is_string() &&
        type_value->as_string() == type) {
      *out = std::move(object);
      return true;
    }
  }
  return false;
}

std::string CreateTempDir() {
  std::error_code ec;
  const std::filesystem::path temp =
      std::filesystem::temp_directory_path(ec);
  if (ec) {
    return {};
  }
  const std::filesystem::path directory =
      temp / ("agent_hub_test_" + agent_hub::common::RandomHex(8));
  std::filesystem::create_directories(directory, ec);
  if (ec) {
    return {};
  }
  return directory.string();
}

std::string TrimWhitespace(std::string text) {
  std::size_t begin = 0;
  while (begin < text.size() &&
         std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return text.substr(begin, end - begin);
}

std::string FindExecutableOnPath(std::string_view name) {
  const char* path_env = std::getenv("PATH");
  if (path_env == nullptr || name.empty()) {
    return {};
  }
  const std::string_view path(path_env);
#ifdef _WIN32
  constexpr char kDelimiter = ';';
#else
  constexpr char kDelimiter = ':';
#endif
  std::size_t start = 0;
  while (start <= path.size()) {
    const std::size_t end = path.find(kDelimiter, start);
    std::string entry(path.substr(
        start, end == std::string_view::npos ? std::string_view::npos
                                             : end - start));
    if (entry.size() >= 2 && entry.front() == '"' && entry.back() == '"') {
      entry = entry.substr(1, entry.size() - 2);
    }
    if (!entry.empty()) {
      std::vector<std::string> candidates = {entry + "/" + std::string(name)};
#ifdef _WIN32
      if (!name.ends_with(".exe")) {
        candidates.push_back(entry + "/" + std::string(name) + ".exe");
      }
#endif
      for (const std::string& candidate : candidates) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec)) {
          return candidate;
        }
      }
    }
    if (end == std::string_view::npos) {
      break;
    }
    start = end + 1;
  }
  return {};
}

bool RunProcessArgs(const std::vector<std::string>& args,
                    const std::string& log_path) {
  ChildProcess process;
  if (!process.Start(args, log_path)) {
    return false;
  }
  int exit_code = -1;
  if (!process.WaitForExit(std::chrono::seconds(20), &exit_code)) {
    process.Stop(false);
    return false;
  }
  return exit_code == 0;
}

bool ExecSqlite(const std::string& db_path, const std::string& sql,
                std::string* error) {
  sqlite3* db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
    if (error != nullptr) {
      *error = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    }
    if (db != nullptr) {
      sqlite3_close(db);
    }
    return false;
  }
  char* message = nullptr;
  const int rc =
      sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &message);
  if (rc != SQLITE_OK && error != nullptr) {
    *error = message != nullptr ? message : sqlite3_errmsg(db);
  }
  if (message != nullptr) {
    sqlite3_free(message);
  }
  sqlite3_close(db);
  return rc == SQLITE_OK;
}

bool QuerySqliteInt64(const std::string& db_path, const std::string& sql,
                      std::int64_t* value, std::string* error) {
  sqlite3* db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
    if (error != nullptr) {
      *error = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
    }
    if (db != nullptr) {
      sqlite3_close(db);
    }
    return false;
  }
  sqlite3_stmt* stmt = nullptr;
  bool ok = false;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
    if (error != nullptr) {
      *error = sqlite3_errmsg(db);
    }
  } else if (sqlite3_step(stmt) == SQLITE_ROW) {
    if (value != nullptr) {
      *value = sqlite3_column_int64(stmt, 0);
    }
    ok = true;
  } else if (error != nullptr) {
    *error = sqlite3_errmsg(db);
  }
  if (stmt != nullptr) {
    sqlite3_finalize(stmt);
  }
  sqlite3_close(db);
  return ok;
}

bool HasStringField(const boost::json::object& object, std::string_view key,
                    std::string_view expected) {
  const boost::json::value* value = object.if_contains(key);
  return value != nullptr && value->is_string() &&
         value->as_string() == expected;
}

std::string StringFieldOrEmpty(const boost::json::object& object,
                               std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_string()) {
    return {};
  }
  return std::string(value->as_string());
}

const boost::json::object* EventPayload(const boost::json::object& event) {
  const boost::json::value* payload = event.if_contains("payload");
  if (payload == nullptr || !payload->is_object()) {
    return nullptr;
  }
  return &payload->as_object();
}

class MockForgeServer {
 public:
  struct RequestRecord {
    std::string method;
    std::string target;
    std::string authorization;
    std::string body;
  };

  MockForgeServer() = default;
  ~MockForgeServer() { Stop(); }
  MockForgeServer(const MockForgeServer&) = delete;
  MockForgeServer& operator=(const MockForgeServer&) = delete;

  bool Start() {
    ErrorCode ec;
    const auto address = asio::ip::make_address("127.0.0.1", ec);
    if (ec) {
      return false;
    }
    const asio::ip::tcp::endpoint endpoint(address, 0);
    acceptor_ = std::make_unique<TcpAcceptor>(io_);
    acceptor_->open(endpoint.protocol(), ec);
    if (ec) {
      return false;
    }
    acceptor_->set_option(asio::socket_base::reuse_address(true), ec);
    if (ec) {
      return false;
    }
    acceptor_->bind(endpoint, ec);
    if (ec) {
      return false;
    }
    acceptor_->listen(asio::socket_base::max_listen_connections, ec);
    if (ec) {
      return false;
    }
    port_ = acceptor_->local_endpoint(ec).port();
    if (ec || port_ == 0) {
      return false;
    }
    DoAccept();
    thread_ = std::thread([this]() { io_.run(); });
    return true;
  }

  void Stop() {
    if (stopped_) {
      return;
    }
    stopped_ = true;
    io_.stop();
    if (thread_.joinable()) {
      thread_.join();
    }
    if (acceptor_) {
      ErrorCode ec;
      acceptor_->close(ec);
      acceptor_.reset();
    }
  }

  std::uint16_t port() const { return port_; }

  void SetPullState(std::string state, bool merged) {
    std::lock_guard<std::mutex> lock(mutex_);
    pull_state_ = std::move(state);
    merged_ = merged;
  }

  void SetCreateStatus(int status) {
    std::lock_guard<std::mutex> lock(mutex_);
    create_status_ = status;
  }

  void SetGetStatus(int status) {
    std::lock_guard<std::mutex> lock(mutex_);
    get_status_ = status;
  }

  std::vector<RequestRecord> Requests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_;
  }

 private:
  void DoAccept() {
    auto socket = std::make_shared<TcpSocket>(io_);
    acceptor_->async_accept(*socket, [this, socket](ErrorCode ec) {
      if (ec) {
        return;
      }
      auto buffer = std::make_shared<beast::flat_buffer>();
      auto request =
          std::make_shared<http::request<http::string_body>>();
      http::async_read(
          *socket, *buffer, *request,
          [this, socket, buffer, request](ErrorCode read_ec,
                                          std::size_t bytes) {
            (void)bytes;
            if (read_ec) {
              return;
            }
            auto response = std::make_shared<http::response<http::string_body>>(
                Handle(*request));
            http::async_write(
                *socket, *response,
                [socket, response](ErrorCode write_ec, std::size_t written) {
                  (void)write_ec;
                  (void)written;
                  ErrorCode close_ec;
                  socket->shutdown(TcpSocket::shutdown_both, close_ec);
                  socket->close(close_ec);
                });
          });
      DoAccept();
    });
  }

  http::response<http::string_body> MakeMockResponse(
      int status, const json::object& body,
      const http::request<http::string_body>& request) {
    http::response<http::string_body> response{
        static_cast<http::status>(status), request.version()};
    response.set(http::field::content_type, "application/json");
    response.body() = json::serialize(body);
    response.keep_alive(false);
    response.prepare_payload();
    return response;
  }

  http::response<http::string_body> MakeMockError(
      int status, std::string message,
      const http::request<http::string_body>& request) {
    json::object body;
    body["message"] = std::move(message);
    return MakeMockResponse(status, body, request);
  }

  http::response<http::string_body> Handle(
      const http::request<http::string_body>& request) {
    RequestRecord record;
    record.method = std::string(request.method_string());
    record.target = std::string(request.target());
    const auto auth_it = request.find(http::field::authorization);
    if (auth_it != request.end()) {
      record.authorization = std::string(auth_it->value());
    }
    record.body = request.body();
    std::lock_guard<std::mutex> lock(mutex_);
    requests_.push_back(record);
    if (record.authorization != "token forge-secret-token") {
      return MakeMockError(401, "unauthorized", request);
    }
    if (record.method == "POST" &&
        record.target == "/api/v1/repos/owner/demo/pulls") {
      if (create_status_ != 0) {
        return MakeMockError(create_status_, "scripted forge error", request);
      }
      ErrorCode ec;
      json::value parsed = json::parse(record.body, ec);
      if (ec || !parsed.is_object()) {
        return MakeMockError(400, "invalid json", request);
      }
      const json::object& object = parsed.as_object();
      const json::value* title = object.if_contains("title");
      const json::value* body = object.if_contains("body");
      const json::value* head = object.if_contains("head");
      const json::value* base = object.if_contains("base");
      if (title == nullptr || !title->is_string() || body == nullptr ||
          !body->is_string() || head == nullptr || !head->is_string() ||
          base == nullptr || !base->is_string()) {
        return MakeMockError(400, "invalid pull request fields", request);
      }
      last_title_ = std::string(title->as_string());
      last_head_ = std::string(head->as_string());
      last_base_ = std::string(base->as_string());
      json::object response;
      response["number"] = 17;
      response["html_url"] = "https://forge.example/owner/demo/pulls/17";
      response["state"] = "open";
      response["merged"] = false;
      response["title"] = last_title_;
      json::object head_object;
      head_object["ref"] = last_head_;
      response["head"] = std::move(head_object);
      json::object base_object;
      base_object["ref"] = last_base_;
      response["base"] = std::move(base_object);
      return MakeMockResponse(201, response, request);
    }
    if (record.method == "GET" &&
        record.target == "/api/v1/repos/owner/demo/pulls/17") {
      if (get_status_ != 0) {
        return MakeMockError(get_status_, "scripted forge error", request);
      }
      json::object response;
      response["number"] = 17;
      response["html_url"] = "https://forge.example/owner/demo/pulls/17";
      response["state"] = pull_state_;
      response["merged"] = merged_;
      response["title"] = last_title_.empty() ? "Forge task" : last_title_;
      json::object head_object;
      head_object["ref"] = last_head_.empty() ? "head" : last_head_;
      response["head"] = std::move(head_object);
      json::object base_object;
      base_object["ref"] = last_base_.empty() ? "main" : last_base_;
      response["base"] = std::move(base_object);
      return MakeMockResponse(200, response, request);
    }
    return MakeMockError(404, "not found", request);
  }

  asio::io_context io_;
  std::unique_ptr<TcpAcceptor> acceptor_;
  std::thread thread_;
  std::uint16_t port_ = 0;
  bool stopped_ = false;
  mutable std::mutex mutex_;
  std::vector<RequestRecord> requests_;
  std::string pull_state_ = "open";
  bool merged_ = false;
  int create_status_ = 0;
  int get_status_ = 0;
  std::string last_title_;
  std::string last_head_;
  std::string last_base_;
};

class HubBlackBoxTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_FALSE(agent_hub::tests::g_hub_bin.empty())
        << "pass --hub-bin=PATH (done by CTest)";
    ASSERT_FALSE(agent_hub::tests::g_worker_bin.empty())
        << "pass --worker-bin=PATH (done by CTest)";
    temp_dir_ = CreateTempDir();
    ASSERT_FALSE(temp_dir_.empty());
    db_path_ = temp_dir_ + "/hub.sqlite3";
    log_path_ = temp_dir_ + "/hub.log";
    spool_path_ = temp_dir_ + "/worker.spool";
    worker_log_path_ = temp_dir_ + "/worker.log";
    port_ = PickFreePort();
    ASSERT_NE(port_, 0);
    std::string error;
    ASSERT_TRUE(StartHub(port_, &error)) << error;
  }

  void TearDown() override {
    worker_process_.Stop(false);
    process_.Stop(false);
    std::error_code ec;
    std::filesystem::remove_all(temp_dir_, ec);
  }

  bool StartHub(std::uint16_t port, std::string* error,
                std::string_view worker_token_a = kWorkerTokenA,
                const std::vector<std::string>& extra_args = {},
                std::string_view wait_tls_ca = {},
                std::string_view wait_tls_server_name = "127.0.0.1") {
    std::vector<std::string> args = {
        agent_hub::tests::g_hub_bin,
        "--bind",
        "127.0.0.1",
        "--port",
        std::to_string(port),
        "--db",
        db_path_,
        "--operator-token",
        kOperatorToken,
        "--worker-token",
        std::string("machine-a=") + std::string(worker_token_a),
        "--worker-token",
        std::string("machine-b=") + kWorkerTokenB,
    };
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    if (!process_.Start(args, log_path_)) {
      *error = "failed to spawn hub";
      return false;
    }
    const bool healthy =
        wait_tls_ca.empty()
            ? WaitForHealth(port, std::chrono::seconds(10))
            : WaitForTlsHealth(port, std::string(wait_tls_ca),
                               std::string(wait_tls_server_name),
                               std::chrono::seconds(10));
    if (!healthy) {
      *error = "hub did not become healthy:\n" +
               ReadFileOrEmpty(log_path_);
      return false;
    }
    return true;
  }

  bool HubRequest(
      std::uint16_t port, std::string_view method, const std::string& target,
      const std::string& body,
      const std::vector<std::pair<std::string, std::string>>& headers,
      HttpResponse* response) {
    if (!ca_path_.empty()) {
      return HttpsRequest(port, method, target, body, headers, ca_path_,
                          "127.0.0.1", response);
    }
    return HttpRequest(port, method, target, body, headers, response);
  }

  bool StartTlsHub(const TestTlsFiles& tls, const std::string& server_cert,
                   const std::string& wait_server_name,
                   const std::string& ca_for_api, std::string* error) {
    process_.Stop(false);
    port_ = PickFreePort();
    if (port_ == 0) {
      *error = "failed to pick free port";
      return false;
    }
    ca_path_ = ca_for_api;
    return StartHub(port_, error, kWorkerTokenA,
                    {"--tls-cert", server_cert, "--tls-key", tls.server_key},
                    tls.ca_cert, wait_server_name);
  }

  std::string LoginCookie() {
    HttpResponse response;
    if (!HubRequest(port_, "POST", "/api/login",
                    std::string("{\"token\":\"") + kOperatorToken + "\"}",
                    {{"Content-Type", "application/json"}}, &response)) {
      return {};
    }
    if (response.status != 200) {
      return {};
    }
    return ExtractCookieValue(response.set_cookie);
  }

  bool GetApi(const std::string& cookie, const std::string& target,
              HttpResponse* response) {
    return HubRequest(port_, "GET", target, "",
                      {{"Cookie", "agent_hub_session=" + cookie}}, response);
  }

  bool PostApi(const std::string& cookie, const std::string& target,
               const std::string& body, HttpResponse* response) {
    return HubRequest(
        port_, "POST", target, body,
        {{"Content-Type", "application/json"},
         {"Cookie", "agent_hub_session=" + cookie}},
        response);
  }

  bool DeleteApi(const std::string& cookie, const std::string& target,
                 HttpResponse* response) {
    return HubRequest(port_, "DELETE", target, "",
                      {{"Cookie", "agent_hub_session=" + cookie}}, response);
  }

  bool CreateTask(const std::string& cookie, const std::string& title,
                  const std::string& repo,
                  const std::vector<std::string>& capabilities,
                  const std::vector<std::string>& path_scope,
                  std::int64_t* task_id) {
    boost::json::object body;
    body["title"] = title;
    body["goal"] = "test goal";
    body["repo"] = repo;
    body["base_ref"] = "main";
    boost::json::array capability_array;
    for (const std::string& capability : capabilities) {
      capability_array.push_back(
          boost::json::value(std::string_view(capability)));
    }
    body["required_capabilities"] = std::move(capability_array);
    boost::json::array scope_array;
    for (const std::string& glob : path_scope) {
      scope_array.push_back(boost::json::value(std::string_view(glob)));
    }
    body["path_scope"] = std::move(scope_array);
    HttpResponse response;
    if (!PostApi(cookie, "/api/tasks", protocol::SerializeJson(body),
                 &response) ||
        response.status != 200) {
      return false;
    }
    auto parsed = protocol::ParseJson(response.body);
    if (!parsed.ok()) {
      return false;
    }
    boost::json::value value = std::move(parsed).TakeValue();
    if (!value.is_object()) {
      return false;
    }
    const boost::json::value* task = value.as_object().if_contains("task");
    if (task == nullptr || !task->is_object()) {
      return false;
    }
    const boost::json::value* id = task->as_object().if_contains("id");
    if (id == nullptr || !id->is_int64()) {
      return false;
    }
    *task_id = id->get_int64();
    return true;
  }

  bool CreateAttachTask(const std::string& cookie,
                        const std::string& title,
                        const std::string& repo,
                        const std::vector<std::string>& capabilities,
                        const std::vector<std::string>& path_scope,
                        std::int64_t* task_id,
                        std::string* attach_code) {
    boost::json::object body;
    body["title"] = title;
    body["goal"] = "attached session task";
    body["repo"] = repo;
    body["base_ref"] = "main";
    body["execution_mode"] = "attach";
    boost::json::array capability_array;
    for (const std::string& capability : capabilities) {
      capability_array.push_back(
          boost::json::value(std::string_view(capability)));
    }
    body["required_capabilities"] = std::move(capability_array);
    boost::json::array scope_array;
    for (const std::string& glob : path_scope) {
      scope_array.push_back(boost::json::value(std::string_view(glob)));
    }
    body["path_scope"] = std::move(scope_array);
    HttpResponse response;
    if (!PostApi(cookie, "/api/tasks", protocol::SerializeJson(body),
                 &response) ||
        response.status != 200) {
      return false;
    }
    const boost::json::object object = ParseObject(response.body);
    const boost::json::object task = ObjectField(object, "task");
    if (!HasStringField(task, "execution_mode", "attach")) {
      return false;
    }
    *task_id = IntField(task, "id");
    *attach_code = StringField(object, "attach_code");
    return *task_id > 0 && !attach_code->empty();
  }

  bool ClaimAndStart(WsClient* worker, std::int64_t task_id,
                     const std::string& session_id) {
    boost::json::object response;
    if (!RequestJson(worker, ClaimTaskFrame(task_id, session_id), &response)) {
      return false;
    }
    if (StringField(response, "type") != "task_claimed") {
      ADD_FAILURE() << "claim failed: " << protocol::SerializeJson(response);
      return false;
    }
    if (!RequestJson(worker, UpdateTaskFrame(task_id, "running", session_id),
                     &response)) {
      return false;
    }
    if (StringField(response, "type") != "task_updated") {
      ADD_FAILURE() << "update failed: " << protocol::SerializeJson(response);
      return false;
    }
    return StringField(ObjectField(response, "task"), "state") == "running";
  }

  std::int64_t AcquireLease(WsClient* worker, std::int64_t task_id,
                            const std::string& repo,
                            const std::string& path_glob,
                            std::int64_t ttl_ms,
                            const std::string& session_id = {}) {
    boost::json::object response;
    if (!RequestJson(worker,
                     AcquireLeaseFrame(task_id, repo, path_glob, ttl_ms,
                                       session_id),
                     &response)) {
      ADD_FAILURE() << "lease acquire failed";
      return 0;
    }
    if (StringField(response, "type") != "lease_granted") {
      ADD_FAILURE() << "lease acquire rejected: "
                    << protocol::SerializeJson(response);
      return 0;
    }
    return IntField(ObjectField(response, "lease"), "id");
  }

  bool WaitForItemState(const std::string& cookie, const std::string& path,
                        std::string_view id_key, std::int64_t id,
                        const std::string& expected_state,
                        std::chrono::milliseconds timeout,
                        boost::json::object* out = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value value;
      if (GetApiJson(cookie, path, &value) && value.is_array()) {
        for (const boost::json::value& item : value.get_array()) {
          if (!item.is_object()) {
            continue;
          }
          const boost::json::object& object = item.as_object();
          const boost::json::value* id_value = object.if_contains(id_key);
          const boost::json::value* state_value = object.if_contains("state");
          if (id_value != nullptr && id_value->is_int64() &&
              id_value->get_int64() == id && state_value != nullptr &&
              state_value->is_string() &&
              state_value->as_string() == expected_state) {
            if (out != nullptr) {
              *out = object;
            }
            return true;
          }
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }

  bool ConnectWorker(WsClient* client, const std::string& token) {
    return client->Connect(
        port_, "/ws/worker",
        {{"Authorization", std::string("Bearer ") + token}});
  }

  bool ConnectUi(WsClient* client, const std::string& cookie) {
    return client->Connect(
        port_, "/ws/ui",
        {{"Cookie", "agent_hub_session=" + cookie}});
  }

  bool ConnectAndRegisterWorker(WsClient* client, const std::string& token,
                                const std::string& machine_id) {
    if (!ConnectWorker(client, token)) {
      return false;
    }
    if (!client->Send(MakeHello(machine_id))) {
      return false;
    }
    std::string frame;
    if (!client->Recv(&frame)) {
      return false;
    }
    return StringField(ParseObject(frame), "type") == "welcome";
  }

  bool StartWorker(const std::string& subcommand,
                   const std::vector<std::string>& extra_args = {},
                   std::string_view token = kWorkerTokenA,
                   std::string_view machine_id = "machine-a") {
    std::vector<std::string> args = {
        agent_hub::tests::g_worker_bin,
        subcommand,
        "--hub-url",
        "ws://127.0.0.1:" + std::to_string(port_) + "/ws/worker",
        "--machine-id",
        std::string(machine_id),
        "--token",
        std::string(token),
        "--spool",
        spool_path_,
        "--heartbeat-interval-ms",
        "200",
        "--reconnect-min-ms",
        "50",
        "--reconnect-max-ms",
        "200",
        "--capability",
        "os:test",
        "--capability",
        "shell:bash",
    };
    if (subcommand == "run") {
      worker_ingest_port_ = PickFreePort();
      if (worker_ingest_port_ == 0) {
        return false;
      }
      const std::vector<std::string> ingest_args = {
          "--ingest-bind", "127.0.0.1", "--ingest-port",
          std::to_string(worker_ingest_port_), "--ingest-token",
          kIngestToken,
      };
      args.insert(args.end(), ingest_args.begin(), ingest_args.end());
    }
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    return worker_process_.Start(args, worker_log_path_);
  }

  bool WaitForWorkerIngestReady(std::uint16_t port,
                                std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      HttpResponse response;
      if (HttpRequest(port, "GET", "/healthz", "",
                      {{"Authorization",
                        std::string("Bearer ") + kIngestToken}},
                      &response) &&
          response.status == 200) {
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }

  bool PostWorkerEvent(const std::string& session_id,
                       const std::string& event_type,
                       const boost::json::value& payload,
                       HttpResponse* response) {
    boost::json::object body;
    body["session_id"] = session_id;
    body["event_type"] = event_type;
    body["payload"] = payload;
    return HttpRequest(
        worker_ingest_port_, "POST", "/events",
        protocol::SerializeJson(body),
        {{"Authorization", std::string("Bearer ") + kIngestToken},
         {"Content-Type", "application/json"}},
        response);
  }

  bool PostWorkerAttach(std::uint16_t port, const std::string& attach_code,
                        const std::string& session_id,
                        const std::string& runtime,
                        const std::string& label,
                        HttpResponse* response) {
    boost::json::object body;
    body["attach_code"] = attach_code;
    body["session_id"] = session_id;
    body["runtime"] = runtime;
    body["label"] = label;
    return HttpRequest(
        port, "POST", "/attach", protocol::SerializeJson(body),
        {{"Authorization", std::string("Bearer ") + kIngestToken},
         {"Content-Type", "application/json"}},
        response);
  }

  bool PostWorkerMessage(std::uint16_t port, const std::string& session_id,
                         const std::string& target_machine_id,
                         const std::string& target_session_id,
                         const std::string& body, HttpResponse* response) {
    boost::json::object object;
    object["session_id"] = session_id;
    object["target_machine_id"] = target_machine_id;
    object["target_session_id"] = target_session_id;
    object["body"] = body;
    return HttpRequest(
        port, "POST", "/messages", protocol::SerializeJson(object),
        {{"Authorization", std::string("Bearer ") + kIngestToken},
         {"Content-Type", "application/json"}},
        response);
  }

  bool WaitForMessageState(const std::string& cookie,
                           std::int64_t message_id,
                           const std::string& expected_state,
                           std::chrono::milliseconds timeout,
                           boost::json::object* out = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value value;
      if (GetApiJson(cookie, "/api/messages", &value) && value.is_array()) {
        for (const boost::json::value& item : value.get_array()) {
          if (!item.is_object()) {
            continue;
          }
          const boost::json::object& object = item.as_object();
          const boost::json::value* id = object.if_contains("id");
          if (id != nullptr && id->is_int64() &&
              id->get_int64() == message_id &&
              HasStringField(object, "state", expected_state)) {
            if (out != nullptr) {
              *out = object;
            }
            return true;
          }
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }

  bool WaitForMessageAbsent(const std::string& cookie,
                            std::int64_t message_id,
                            std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value value;
      const bool have_snapshot =
          GetApiJson(cookie, "/api/messages", &value) && value.is_array();
      if (have_snapshot) {
        bool found = false;
        for (const boost::json::value& item : value.get_array()) {
          if (item.is_object() &&
              IntField(item.as_object(), "id") == message_id) {
            found = true;
            break;
          }
        }
        if (!found) {
          return true;
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }

  bool GetApiJson(const std::string& cookie, const std::string& target,
                  boost::json::value* out) {
    HttpResponse response;
    if (!GetApi(cookie, target, &response) || response.status != 200) {
      return false;
    }
    auto parsed = protocol::ParseJson(response.body);
    if (!parsed.ok()) {
      return false;
    }
    *out = std::move(parsed).TakeValue();
    return true;
  }

  bool GetTaskJson(const std::string& cookie, std::int64_t task_id,
                   boost::json::object* out) {
    boost::json::value value;
    if (!GetApiJson(cookie, "/api/tasks", &value) || !value.is_array()) {
      return false;
    }
    for (const boost::json::value& item : value.get_array()) {
      if (!item.is_object()) {
        continue;
      }
      const boost::json::object& object = item.as_object();
      const boost::json::value* id = object.if_contains("id");
      if (id != nullptr && id->is_int64() && id->get_int64() == task_id) {
        *out = object;
        return true;
      }
    }
    return false;
  }

  bool GetAlerts(const std::string& cookie,
                 std::vector<boost::json::object>* out) {
    boost::json::value value;
    if (!GetApiJson(cookie, "/api/alerts?limit=500", &value) ||
        !value.is_array()) {
      return false;
    }
    out->clear();
    for (const boost::json::value& item : value.get_array()) {
      if (item.is_object()) {
        out->push_back(item.as_object());
      }
    }
    return true;
  }

  bool WaitForAlert(
      const std::string& cookie,
      const std::function<bool(const boost::json::object&)>& matches,
      std::chrono::milliseconds timeout,
      boost::json::object* out = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      std::vector<boost::json::object> alerts;
      if (GetAlerts(cookie, &alerts)) {
        for (const boost::json::object& alert : alerts) {
          if (matches(alert)) {
            if (out != nullptr) {
              *out = alert;
            }
            return true;
          }
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }

  bool WaitForAlertAbsent(const std::string& cookie,
                          std::int64_t alert_id,
                          std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      std::vector<boost::json::object> alerts;
      if (GetAlerts(cookie, &alerts)) {
        bool found = false;
        for (const boost::json::object& alert : alerts) {
          if (IntField(alert, "id") == alert_id) {
            found = true;
            break;
          }
        }
        if (!found) {
          return true;
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }

  bool WaitForOnlineMachine(const std::string& cookie,
                            const std::string& machine_id,
                            std::chrono::milliseconds timeout,
                            boost::json::object* out) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value value;
      if (GetApiJson(cookie, "/api/machines", &value) && value.is_array()) {
        for (const boost::json::value& item : value.get_array()) {
          if (!item.is_object()) {
            continue;
          }
          const boost::json::object& object = item.as_object();
          const boost::json::value* id = object.if_contains("machine_id");
          const boost::json::value* online = object.if_contains("online");
          if (id != nullptr && id->is_string() &&
              id->as_string() == machine_id && online != nullptr &&
              online->is_bool() && online->get_bool()) {
            if (out != nullptr) {
              *out = object;
            }
            return true;
          }
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }

  bool StartManagedWorker(const std::string& mode,
                          const std::vector<std::string>& extra_args = {}) {
    if (agent_hub::tests::g_node_bin.empty() ||
        agent_hub::tests::g_fake_acp_agent.empty()) {
      return false;
    }
    std::vector<std::string> args = {
        "--acp-runtime",
        "fake=" + agent_hub::tests::g_node_bin,
        "--acp-runtime-arg",
        "fake=" + agent_hub::tests::g_fake_acp_agent,
        "--acp-runtime-arg",
        "fake=--mode=" + mode,
    };
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    return StartWorker("run", args);
  }

  bool WaitForManagedSessionState(const std::string& cookie,
                                  const std::string& session_id,
                                  const std::string& expected_state,
                                  std::chrono::milliseconds timeout,
                                  boost::json::object* out = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value value;
      if (GetApiJson(cookie, "/api/managed-sessions/" + session_id,
                     &value) &&
          value.is_object()) {
        const boost::json::object& session = value.as_object();
        if (StringFieldOrEmpty(session, "state") == expected_state) {
          if (out != nullptr) {
            *out = session;
          }
          return true;
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }

  bool GetSessionItems(const std::string& cookie,
                       const std::string& session_id,
                       std::int64_t after_seq, int limit,
                       boost::json::object* out) {
    boost::json::value value;
    const std::string target = "/api/managed-sessions/" + session_id +
                               "/items?after_seq=" +
                               std::to_string(after_seq) + "&limit=" +
                               std::to_string(limit);
    if (!GetApiJson(cookie, target, &value) || !value.is_object()) {
      return false;
    }
    *out = value.as_object();
    return true;
  }

  bool CreateScratchManagedSession(const std::string& cookie,
                                   std::string* session_id,
                                   boost::json::object* session_out = nullptr) {
    HttpResponse response;
    if (!PostApi(cookie, "/api/managed-sessions",
                 R"({"machine_id":"machine-a","workspace_kind":"scratch","runtime":"fake"})",
                 &response) ||
        response.status != 200) {
      return false;
    }
    auto parsed = protocol::ParseJson(response.body);
    if (!parsed.ok() || !parsed.value().is_object()) {
      return false;
    }
    const boost::json::object& object = parsed.value().as_object();
    const boost::json::value* session = object.if_contains("session");
    if (session == nullptr || !session->is_object()) {
      return false;
    }
    const boost::json::object& session_object = session->as_object();
    const boost::json::value* id = session_object.if_contains("session_id");
    if (id == nullptr || !id->is_string() || id->as_string().empty()) {
      return false;
    }
    *session_id = std::string(id->as_string());
    if (session_out != nullptr) {
      *session_out = session_object;
    }
    return true;
  }

  bool WaitForSessionIdleAndItems(const std::string& cookie,
                                  const std::string& session_id,
                                  int min_items,
                                  std::chrono::milliseconds timeout,
                                  boost::json::object* session_out = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value detail;
      boost::json::object page;
      if (GetApiJson(cookie, "/api/managed-sessions/" + session_id,
                     &detail) &&
          detail.is_object() &&
          StringFieldOrEmpty(detail.as_object(), "state") == "idle" &&
          GetSessionItems(cookie, session_id, 0, 200, &page)) {
        const boost::json::value* items = page.if_contains("items");
        if (items != nullptr && items->is_array() &&
            static_cast<int>(items->get_array().size()) >= min_items) {
          if (session_out != nullptr) {
            *session_out = detail.as_object();
          }
          return true;
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }

  bool WaitForPendingSessionGate(const std::string& cookie,
                                 const std::string& session_id,
                                 std::chrono::milliseconds timeout,
                                 boost::json::object* out) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value value;
      if (GetApiJson(cookie, "/api/gates", &value) && value.is_array()) {
        for (const boost::json::value& item : value.get_array()) {
          if (!item.is_object()) {
            continue;
          }
          const boost::json::object& gate = item.as_object();
          if (StringFieldOrEmpty(gate, "session_id") == session_id &&
              StringFieldOrEmpty(gate, "state") == "pending" &&
              IntField(gate, "task_id") == 0) {
            if (out != nullptr) {
              *out = gate;
            }
            return true;
          }
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }

  bool WaitForSessionState(const std::string& cookie,
                           const std::string& machine_id,
                           const std::string& session_id,
                           const std::string& expected_state,
                           std::chrono::milliseconds timeout,
                           boost::json::object* out = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value value;
      if (GetApiJson(cookie, "/api/sessions", &value) && value.is_array()) {
        for (const boost::json::value& item : value.get_array()) {
          if (!item.is_object()) {
            continue;
          }
          const boost::json::object& session = item.as_object();
          if (StringFieldOrEmpty(session, "machine_id") == machine_id &&
              StringFieldOrEmpty(session, "session_id") == session_id &&
              StringFieldOrEmpty(session, "state") == expected_state) {
            if (out != nullptr) {
              *out = session;
            }
            return true;
          }
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }

  bool WaitForEvents(const std::string& cookie,
                     const std::string& machine_id,
                     const std::string& session_id, std::size_t count,
                     std::chrono::milliseconds timeout,
                     boost::json::array* out = nullptr) {
    const std::string target = "/api/events?limit=500&machine_id=" +
                               machine_id + "&session_id=" + session_id;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value value;
      if (GetApiJson(cookie, target, &value) && value.is_array()) {
        const bool ready = count == 0
                               ? value.get_array().empty()
                               : value.get_array().size() >= count;
        if (ready) {
          if (out != nullptr) {
            *out = std::move(value.as_array());
          }
          return true;
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }

  bool WaitForEventMatching(
      const std::string& cookie, const std::string& machine_id,
      const std::function<bool(const boost::json::object&)>& matches,
      std::chrono::milliseconds timeout, boost::json::object* out = nullptr) {
    const std::string target =
        "/api/events?limit=500&machine_id=" + machine_id;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value value;
      if (GetApiJson(cookie, target, &value) && value.is_array()) {
        for (const boost::json::value& item : value.get_array()) {
          if (item.is_object() && matches(item.as_object())) {
            if (out != nullptr) {
              *out = item.as_object();
            }
            return true;
          }
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }

  bool WaitForGateForTask(const std::string& cookie, std::int64_t task_id,
                          const std::string& expected_state,
                          std::chrono::milliseconds timeout,
                          boost::json::object* out = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value value;
      if (GetApiJson(cookie, "/api/gates", &value) && value.is_array()) {
        for (const boost::json::value& item : value.get_array()) {
          if (!item.is_object()) {
            continue;
          }
          const boost::json::object& gate = item.as_object();
          const boost::json::value* gate_task = gate.if_contains("task_id");
          if (gate_task != nullptr && gate_task->is_int64() &&
              gate_task->get_int64() == task_id &&
              HasStringField(gate, "state", expected_state)) {
            if (out != nullptr) {
              *out = gate;
            }
            return true;
          }
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }

  bool CreateManagedTask(const std::string& cookie,
                         const std::string& title,
                         const std::string& goal,
                         const std::string& repo,
                         const std::string& machine_id,
                         const std::string& runtime,
                         HttpResponse* response) {
    boost::json::object body;
    body["title"] = title;
    body["goal"] = goal;
    body["repo"] = repo;
    body["base_ref"] = "main";
    body["execution_mode"] = "managed";
    body["machine_id"] = machine_id;
    body["runtime"] = runtime;
    return PostApi(cookie, "/api/tasks", protocol::SerializeJson(body),
                   response);
  }

  bool WaitForTaskState(const std::string& cookie, std::int64_t task_id,
                        const std::string& expected_state,
                        std::chrono::milliseconds timeout,
                        boost::json::object* out = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      boost::json::value value;
      if (GetApiJson(cookie, "/api/tasks/" + std::to_string(task_id),
                     &value) &&
          value.is_object() &&
          StringFieldOrEmpty(value.as_object(), "state") == expected_state) {
        if (out != nullptr) {
          *out = value.as_object();
        }
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }

  bool InitGitRepo(const std::string& git_path,
                   const std::string& repo_path) {
    std::error_code ec;
    std::filesystem::create_directories(repo_path, ec);
    if (ec) {
      return false;
    }
    const std::string log_path = temp_dir_ + "/git_test.log";
    if (!RunProcessArgs({git_path, "init", "-b", "main", repo_path},
                        log_path)) {
      return false;
    }
    if (!RunProcessArgs({git_path, "-C", repo_path, "config",
                         "user.email", "test@example.com"},
                        log_path)) {
      return false;
    }
    if (!RunProcessArgs({git_path, "-C", repo_path, "config", "user.name",
                         "Agent Hub Test"},
                        log_path)) {
      return false;
    }
    {
      std::ofstream readme(repo_path + "/README.md");
      if (!readme) {
        return false;
      }
      readme << "# test repo\n";
    }
    if (!RunProcessArgs(
            {git_path, "-C", repo_path, "add", "README.md"}, log_path)) {
      return false;
    }
    return RunProcessArgs(
        {git_path, "-C", repo_path, "commit", "-m", "initial commit"},
        log_path);
  }

  bool InitBareRemoteWithSeed(const std::string& git_path,
                              const std::string& repo_path,
                              const std::string& bare_path) {
    if (!InitGitRepo(git_path, repo_path)) {
      return false;
    }
    const std::string log_path = temp_dir_ + "/git_fixture.log";
    if (!RunProcessArgs(
            {git_path, "init", "--bare", "--initial-branch=main", bare_path},
            log_path)) {
      return false;
    }
    if (!RunProcessArgs(
            {git_path, "-C", repo_path, "remote", "add", "origin", bare_path},
            log_path)) {
      return false;
    }
    return RunProcessArgs(
        {git_path, "-C", repo_path, "push", "-u", "origin", "main"}, log_path);
  }

  void ResetHubStorage() {
    std::error_code ec;
    std::filesystem::remove(db_path_, ec);
    std::filesystem::remove(db_path_ + "-wal", ec);
    std::filesystem::remove(db_path_ + "-shm", ec);
  }

  ChildProcess process_;
  ChildProcess worker_process_;
  std::string temp_dir_;
  std::string db_path_;
  std::string log_path_;
  std::string spool_path_;
  std::string worker_log_path_;
  std::string ca_path_;
  std::uint16_t port_ = 0;
  std::uint16_t worker_ingest_port_ = 0;
};

TEST_F(HubBlackBoxTest, HealthAndStaticAssets) {
  HttpResponse response;
  ASSERT_TRUE(HttpRequest(port_, "GET", "/healthz", "", {}, &response));
  EXPECT_EQ(response.status, 200u);
  const boost::json::object health = ParseObject(response.body);
  EXPECT_EQ(StringField(health, "status"), "ok");
  EXPECT_EQ(StringField(health, "version"), agent_hub::common::kVersion);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/", "", {}, &response));
  EXPECT_EQ(response.status, 200u);
  EXPECT_EQ(response.content_type, "text/html; charset=utf-8");
  EXPECT_NE(response.body.find("Agent Hub Console"), std::string::npos);
  EXPECT_NE(response.body.find("/console/assets/app.js?v="),
            std::string::npos);
  EXPECT_NE(response.body.find("<style>"), std::string::npos);
  EXPECT_NE(response.body.find("bg-slate-950"), std::string::npos);
  EXPECT_EQ(response.body.find("rel=\"stylesheet\""), std::string::npos);
  EXPECT_NE(response.body.find("<div id=\"root\">"), std::string::npos);
  EXPECT_EQ(response.body.find("alerts-list"), std::string::npos);
  EXPECT_EQ(response.body.find("message-send-form"), std::string::npos);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/app.js", "", {}, &response));
  EXPECT_EQ(response.status, 404u);
  ASSERT_TRUE(HttpRequest(port_, "GET", "/app.css", "", {}, &response));
  EXPECT_EQ(response.status, 404u);
  ASSERT_TRUE(HttpRequest(port_, "GET", "/v1", "", {}, &response));
  EXPECT_EQ(response.status, 404u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console", "", {}, &response));
  EXPECT_EQ(response.status, 200u);
  EXPECT_EQ(response.content_type, "text/html; charset=utf-8");
  EXPECT_NE(response.body.find("Agent Hub Console"), std::string::npos);
  EXPECT_NE(response.body.find("/console/assets/app.js?v="),
            std::string::npos);
  EXPECT_NE(response.body.find("<style>"), std::string::npos);
  EXPECT_NE(response.body.find("bg-slate-950"), std::string::npos);
  EXPECT_EQ(response.body.find("rel=\"stylesheet\""), std::string::npos);
  EXPECT_NE(response.body.find("<div id=\"root\">"), std::string::npos);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/sessions", "", {},
                          &response));
  EXPECT_EQ(response.status, 200u);
  EXPECT_NE(response.body.find("Agent Hub Console"), std::string::npos);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/sessions/sess-example",
                          "", {}, &response));
  EXPECT_EQ(response.status, 200u);
  EXPECT_NE(response.body.find("Agent Hub Console"), std::string::npos);

  std::string bundle;
  for (const char* asset_path : {"/console/assets/app.js",
                                "/console/assets/vendor.js",
                                "/console/assets/shared.js",
                                "/console/assets/pages-sessions.js",
                                "/console/assets/pages-ops.js",
                                "/console/assets/pages-views.js"}) {
    ASSERT_TRUE(HttpRequest(port_, "GET", asset_path, "", {}, &response));
    EXPECT_EQ(response.status, 200u);
    EXPECT_EQ(response.content_type, "text/javascript; charset=utf-8");
    EXPECT_FALSE(response.body.empty());
    bundle += response.body;
    bundle += "\n";
  }
  EXPECT_NE(bundle.find("Managed sessions"), std::string::npos);
  EXPECT_NE(bundle.find("Observed sessions"), std::string::npos);
  EXPECT_NE(bundle.find("New session"), std::string::npos);
  EXPECT_NE(bundle.find("No session selected"), std::string::npos);
  EXPECT_NE(bundle.find("Permission required"), std::string::npos);
  EXPECT_NE(bundle.find("/api/managed-sessions"), std::string::npos);
  EXPECT_NE(bundle.find("session_delta"), std::string::npos);
  EXPECT_NE(bundle.find("Waiting approval"), std::string::npos);
  EXPECT_NE(bundle.find("Load more items"), std::string::npos);

  EXPECT_NE(bundle.find("Task actions"), std::string::npos);
  EXPECT_NE(bundle.find("Activity"), std::string::npos);
  EXPECT_NE(bundle.find("No alerts match the current filters."),
            std::string::npos);
  EXPECT_NE(bundle.find("No agent messages match the current filters."),
            std::string::npos);
  EXPECT_NE(bundle.find("No leases yet."), std::string::npos);
  EXPECT_NE(bundle.find("No checkpoints yet."), std::string::npos);
  EXPECT_NE(bundle.find("Revoke token"), std::string::npos);
  EXPECT_NE(bundle.find("Export checkpoint"), std::string::npos);
  EXPECT_NE(bundle.find("/api/events"), std::string::npos);
  EXPECT_NE(bundle.find("/api/checkpoints"), std::string::npos);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/activity", "", {},
                          &response));
  EXPECT_EQ(response.status, 200u);
  EXPECT_NE(response.body.find("Agent Hub Console"), std::string::npos);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/audit", "", {},
                          &response));
  EXPECT_EQ(response.status, 200u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/alerts", "", {},
                          &response));
  EXPECT_EQ(response.status, 200u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/leases", "", {},
                          &response));
  EXPECT_EQ(response.status, 200u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/messages", "", {},
                          &response));
  EXPECT_EQ(response.status, 200u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/checkpoints", "", {},
                          &response));
  EXPECT_EQ(response.status, 200u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/gates", "", {},
                          &response));
  EXPECT_EQ(response.status, 200u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/assets/app.css", "", {},
                          &response));
  EXPECT_EQ(response.status, 200u);
  EXPECT_EQ(response.content_type, "text/css; charset=utf-8");
  EXPECT_NE(response.body.find("bg-slate-950"), std::string::npos);
  EXPECT_NE(response.body.find("--tw-"), std::string::npos);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/assets/missing.js", "", {},
                          &response));
  EXPECT_EQ(response.status, 404u);

  ASSERT_TRUE(HttpRequest(port_, "POST", "/console", "", {}, &response));
  EXPECT_EQ(response.status, 405u);

  ASSERT_TRUE(HttpRequest(port_, "POST", "/", "", {}, &response));
  EXPECT_EQ(response.status, 405u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/api/machines", "", {}, &response));
  EXPECT_EQ(response.status, 401u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/no-such-route", "", {}, &response));
  EXPECT_EQ(response.status, 404u);
}

TEST_F(HubBlackBoxTest, ConsoleAssetsSupportGzipAndConditionalGet) {
  HttpResponse identity;
  ASSERT_TRUE(
      HttpRequest(port_, "GET", "/console/assets/app.js", "", {}, &identity));
  EXPECT_EQ(identity.status, 200u);
  EXPECT_TRUE(identity.content_encoding.empty());
  EXPECT_EQ(identity.cache_control, "no-cache");
  EXPECT_FALSE(identity.etag.empty());
  EXPECT_EQ(identity.vary, "Accept-Encoding");

  HttpResponse compressed;
  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/assets/app.js", "",
                          {{"Accept-Encoding", "gzip"}}, &compressed));
  EXPECT_EQ(compressed.status, 200u);
  EXPECT_EQ(compressed.content_encoding, "gzip");
  EXPECT_EQ(compressed.content_type, "text/javascript; charset=utf-8");
  EXPECT_EQ(compressed.cache_control, "no-cache");
  EXPECT_EQ(compressed.vary, "Accept-Encoding");
  EXPECT_NE(compressed.etag, identity.etag);
  EXPECT_NE(compressed.etag.find("-gzip"), std::string::npos);
  EXPECT_LT(compressed.body.size(), identity.body.size());
  ASSERT_GE(compressed.body.size(), 2u);
  EXPECT_EQ(static_cast<unsigned char>(compressed.body[0]), 0x1fu);
  EXPECT_EQ(static_cast<unsigned char>(compressed.body[1]), 0x8bu);

  HttpResponse revalidated;
  ASSERT_TRUE(HttpRequest(
      port_, "GET", "/console/assets/app.js", "",
      {{"Accept-Encoding", "gzip"}, {"If-None-Match", compressed.etag}},
      &revalidated));
  EXPECT_EQ(revalidated.status, 304u);
  EXPECT_TRUE(revalidated.body.empty());
  EXPECT_EQ(revalidated.etag, compressed.etag);
  EXPECT_EQ(revalidated.cache_control, "no-cache");

  HttpResponse refused_gzip;
  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/assets/app.js", "",
                          {{"Accept-Encoding", "gzip;q=0"}}, &refused_gzip));
  EXPECT_EQ(refused_gzip.status, 200u);
  EXPECT_TRUE(refused_gzip.content_encoding.empty());
  EXPECT_EQ(refused_gzip.etag, identity.etag);
  EXPECT_EQ(refused_gzip.body, identity.body);

  HttpResponse css;
  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/assets/app.css", "",
                          {{"Accept-Encoding", "br, gzip;q=0.5"}}, &css));
  EXPECT_EQ(css.status, 200u);
  EXPECT_EQ(css.content_encoding, "gzip");
  EXPECT_EQ(css.content_type, "text/css; charset=utf-8");

  HttpResponse index;
  ASSERT_TRUE(HttpRequest(port_, "GET", "/console/history", "", {}, &index));
  EXPECT_EQ(index.status, 200u);
  EXPECT_EQ(index.content_type, "text/html; charset=utf-8");
  EXPECT_EQ(index.cache_control, "no-cache");
  EXPECT_FALSE(index.etag.empty());
  const std::string app_marker = "/console/assets/app.js?v=";
  const std::size_t app_pos = index.body.find(app_marker);
  ASSERT_NE(app_pos, std::string::npos);
  const std::size_t app_end = index.body.find('"', app_pos);
  ASSERT_NE(app_end, std::string::npos);
  const std::string versioned_app =
      index.body.substr(app_pos, app_end - app_pos);
  EXPECT_NE(index.body.find("/console/assets/vendor.js?v="),
            std::string::npos);
  EXPECT_NE(index.body.find("/console/assets/shared.js?v="),
            std::string::npos);
  EXPECT_NE(index.body.find("<style>"), std::string::npos);

  HttpResponse immutable;
  ASSERT_TRUE(HttpRequest(port_, "GET", versioned_app, "",
                          {{"Accept-Encoding", "gzip"}}, &immutable));
  EXPECT_EQ(immutable.status, 200u);
  EXPECT_EQ(immutable.content_encoding, "gzip");
  EXPECT_EQ(immutable.cache_control,
            "public, max-age=31536000, immutable");
  EXPECT_EQ(immutable.vary, "Accept-Encoding");
  EXPECT_LT(immutable.body.size(), identity.body.size());
  ASSERT_GE(immutable.body.size(), 2u);
  EXPECT_EQ(static_cast<unsigned char>(immutable.body[0]), 0x1fu);
  EXPECT_EQ(static_cast<unsigned char>(immutable.body[1]), 0x8bu);

  HttpResponse immutable_not_modified;
  ASSERT_TRUE(HttpRequest(
      port_, "GET", versioned_app, "",
      {{"Accept-Encoding", "gzip"}, {"If-None-Match", immutable.etag}},
      &immutable_not_modified));
  EXPECT_EQ(immutable_not_modified.status, 304u);
  EXPECT_EQ(immutable_not_modified.cache_control,
            "public, max-age=31536000, immutable");

  HttpResponse compressed_index;
  ASSERT_TRUE(HttpRequest(port_, "GET", "/", "",
                          {{"Accept-Encoding", "gzip"}}, &compressed_index));
  EXPECT_EQ(compressed_index.status, 200u);
  EXPECT_EQ(compressed_index.content_encoding, "gzip");
  EXPECT_EQ(compressed_index.cache_control, "no-cache");
  EXPECT_LT(compressed_index.body.size(), index.body.size());
}

TEST_F(HubBlackBoxTest, LoginIssuesHttpOnlyCookie) {
  HttpResponse response;
  ASSERT_TRUE(HttpRequest(port_, "POST", "/api/login",
                          "{\"token\":\"wrong\"}",
                          {{"Content-Type", "application/json"}}, &response));
  EXPECT_EQ(response.status, 401u);

  ASSERT_TRUE(HttpRequest(
      port_, "POST", "/api/login",
      std::string("{\"token\":\"") + kOperatorToken + "\"}",
      {{"Content-Type", "application/json"}}, &response));
  EXPECT_EQ(response.status, 200u);
  EXPECT_NE(response.set_cookie.find("agent_hub_session="), std::string::npos);
  EXPECT_NE(response.set_cookie.find("HttpOnly"), std::string::npos);
  EXPECT_NE(response.set_cookie.find("SameSite=Strict"), std::string::npos);

  const std::string cookie = ExtractCookieValue(response.set_cookie);
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(GetApi(cookie, "/api/machines", &response));
  EXPECT_EQ(response.status, 200u);
  EXPECT_TRUE(ParseArray(response.body).empty());

  ASSERT_TRUE(HttpRequest(port_, "GET", "/api/machines", "",
                          {{"Cookie", "agent_hub_session=deadbeef"}},
                          &response));
  EXPECT_EQ(response.status, 401u);
}

TEST_F(HubBlackBoxTest, RejectsUnauthenticatedWebSockets) {
  const std::vector<std::pair<std::string, std::string>> upgrade_headers = {
      {"Connection", "Upgrade"},
      {"Upgrade", "websocket"},
      {"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="},
      {"Sec-WebSocket-Version", "13"},
  };
  HttpResponse response;
  ASSERT_TRUE(HttpRequest(port_, "GET", "/ws/worker", "", upgrade_headers,
                          &response));
  EXPECT_EQ(response.status, 401u);

  auto bad_token_headers = upgrade_headers;
  bad_token_headers.emplace_back("Authorization", "Bearer wrong-token");
  ASSERT_TRUE(HttpRequest(port_, "GET", "/ws/worker", "", bad_token_headers,
                          &response));
  EXPECT_EQ(response.status, 401u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/ws/ui", "", upgrade_headers,
                          &response));
  EXPECT_EQ(response.status, 401u);

  WsClient worker;
  EXPECT_FALSE(worker.Connect(port_, "/ws/worker", {}));
  EXPECT_FALSE(worker.Connect(port_, "/ws/worker",
                              {{"Authorization", "Bearer wrong-token"}}));
  WsClient ui;
  EXPECT_FALSE(ui.Connect(port_, "/ws/ui", {}));

  // Sanity: valid credentials upgrade successfully.
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  EXPECT_TRUE(ConnectWorker(&worker, kWorkerTokenA));
  EXPECT_TRUE(ConnectUi(&ui, cookie));
}

TEST_F(HubBlackBoxTest, WorkerProtocolAndUiNotifications) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient ui;
  ASSERT_TRUE(ConnectUi(&ui, cookie));

  WsClient worker;
  ASSERT_TRUE(ConnectWorker(&worker, kWorkerTokenA));
  ASSERT_TRUE(worker.Send(MakeHello("machine-a")));

  std::string frame;
  ASSERT_TRUE(worker.Recv(&frame));
  const boost::json::object welcome = ParseObject(frame);
  EXPECT_EQ(StringField(welcome, "type"), "welcome");
  EXPECT_EQ(IntField(welcome, "protocol_version"), 2);
  EXPECT_EQ(StringField(welcome, "machine_id"), "machine-a");

  ASSERT_TRUE(ui.Recv(&frame));
  const boost::json::object machine_notification = ParseObject(frame);
  EXPECT_EQ(StringField(machine_notification, "type"), "machine");
  EXPECT_EQ(StringField(machine_notification, "machine_id"), "machine-a");

  HttpResponse response;
  ASSERT_TRUE(GetApi(cookie, "/api/machines", &response));
  ASSERT_EQ(response.status, 200u);
  const boost::json::array machines = ParseArray(response.body);
  ASSERT_EQ(machines.size(), 1u);
  const boost::json::object machine = machines[0].as_object();
  EXPECT_EQ(StringField(machine, "machine_id"), "machine-a");
  EXPECT_TRUE(BoolField(machine, "online"));
  const boost::json::value* capabilities = machine.if_contains("capabilities");
  ASSERT_NE(capabilities, nullptr);
  ASSERT_TRUE(capabilities->is_array());
  EXPECT_EQ(capabilities->get_array().size(), 2u);

  ASSERT_TRUE(worker.Send("{\"type\":\"heartbeat\"}"));

  ASSERT_TRUE(worker.Send(
      MakeEvents("s1", {{1, "tool_call"}, {2, "tool_result"}})));
  ASSERT_TRUE(worker.Recv(&frame));
  const boost::json::object ack_two = ParseObject(frame);
  EXPECT_EQ(StringField(ack_two, "type"), "cursor_ack");
  EXPECT_EQ(StringField(ack_two, "session_id"), "s1");
  EXPECT_EQ(IntField(ack_two, "acked_seq"), 2);

  ASSERT_TRUE(ui.Recv(&frame));
  const boost::json::object first_event = ParseObject(frame);
  EXPECT_EQ(StringField(first_event, "type"), "event");
  EXPECT_EQ(StringField(first_event, "machine_id"), "machine-a");
  EXPECT_EQ(StringField(first_event, "session_id"), "s1");
  EXPECT_EQ(IntField(first_event, "seq"), 1);
  EXPECT_EQ(StringField(first_event, "event_type"), "tool_call");
  EXPECT_GT(IntField(first_event, "id"), 0);
  EXPECT_GT(IntField(first_event, "received_at_ms"), 0);

  ASSERT_TRUE(ui.Recv(&frame));
  EXPECT_EQ(IntField(ParseObject(frame), "seq"), 2);

  // Duplicate delivery is ignored by the ledger and produces no new
  // notification or cursor movement.
  ASSERT_TRUE(worker.Send(MakeEvents("s1", {{1, "tool_call"}})));
  ASSERT_TRUE(worker.Recv(&frame));
  const boost::json::object ack_duplicate = ParseObject(frame);
  EXPECT_EQ(StringField(ack_duplicate, "type"), "cursor_ack");
  EXPECT_EQ(IntField(ack_duplicate, "acked_seq"), 2);

  ASSERT_TRUE(worker.Send(MakeEvents("s1", {{3, "tool_call"}})));
  ASSERT_TRUE(worker.Recv(&frame));
  const boost::json::object ack_three = ParseObject(frame);
  EXPECT_EQ(IntField(ack_three, "acked_seq"), 3);

  ASSERT_TRUE(ui.Recv(&frame));
  EXPECT_EQ(IntField(ParseObject(frame), "seq"), 3);

  ASSERT_TRUE(GetApi(cookie, "/api/events?limit=10", &response));
  ASSERT_EQ(response.status, 200u);
  const boost::json::array events = ParseArray(response.body);
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(IntField(events[0].as_object(), "seq"), 3);
  EXPECT_EQ(IntField(events[1].as_object(), "seq"), 2);
  EXPECT_EQ(IntField(events[2].as_object(), "seq"), 1);
  EXPECT_EQ(StringField(events[0].as_object(), "event_type"), "tool_call");

  ASSERT_TRUE(GetApi(cookie, "/api/sessions", &response));
  ASSERT_EQ(response.status, 200u);
  const boost::json::array sessions = ParseArray(response.body);
  ASSERT_EQ(sessions.size(), 1u);
  const boost::json::object session = sessions[0].as_object();
  EXPECT_EQ(StringField(session, "machine_id"), "machine-a");
  EXPECT_EQ(StringField(session, "session_id"), "s1");
  EXPECT_EQ(IntField(session, "acked_seq"), 3);
  EXPECT_GT(IntField(session, "last_event_ms"), 0);

  for (const char* path :
       {"/api/tasks", "/api/leases", "/api/gates", "/api/checkpoints"}) {
    ASSERT_TRUE(GetApi(cookie, path, &response)) << path;
    EXPECT_EQ(response.status, 200u) << path;
    EXPECT_TRUE(ParseArray(response.body).empty()) << path;
  }

  ASSERT_TRUE(worker.Send("not json"));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "code"), "bad_json");

  ASSERT_TRUE(worker.Send("{\"type\":\"mystery\"}"));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "code"), "unknown_type");

  ASSERT_TRUE(worker.Send(MakeHello("machine-a")));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "code"), "unexpected_message");

  ASSERT_TRUE(worker.Send(MakeEvents("s1", {{4, "tool_call"}})));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(IntField(ParseObject(frame), "acked_seq"), 4);
  ASSERT_TRUE(ui.Recv(&frame));
  EXPECT_EQ(IntField(ParseObject(frame), "seq"), 4);
}

TEST_F(HubBlackBoxTest, HelloValidationAndVersionRefusal) {
  std::string frame;

  // Unsupported protocol version: explicit error, then connection closes.
  WsClient version_worker;
  ASSERT_TRUE(ConnectWorker(&version_worker, kWorkerTokenA));
  ASSERT_TRUE(version_worker.Send(MakeHello("machine-a", 999)));
  ASSERT_TRUE(version_worker.Recv(&frame));
  const boost::json::object version_error = ParseObject(frame);
  EXPECT_EQ(StringField(version_error, "type"), "error");
  EXPECT_EQ(StringField(version_error, "code"), "unsupported_version");
  EXPECT_FALSE(version_worker.Recv(&frame));

  // A full protocol v1 hello is refused with a clear version error.
  WsClient v1_worker;
  ASSERT_TRUE(ConnectWorker(&v1_worker, kWorkerTokenA));
  ASSERT_TRUE(v1_worker.Send(MakeHello("machine-a", 1)));
  ASSERT_TRUE(v1_worker.Recv(&frame));
  const boost::json::object v1_error = ParseObject(frame);
  EXPECT_EQ(StringField(v1_error, "type"), "error");
  EXPECT_EQ(StringField(v1_error, "code"), "unsupported_version");
  EXPECT_FALSE(v1_worker.Recv(&frame));

  // machine_id in hello must match the bearer token's machine.
  WsClient mismatch_worker;
  ASSERT_TRUE(ConnectWorker(&mismatch_worker, kWorkerTokenA));
  ASSERT_TRUE(mismatch_worker.Send(MakeHello("machine-b")));
  ASSERT_TRUE(mismatch_worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "code"), "machine_mismatch");
  EXPECT_FALSE(mismatch_worker.Recv(&frame));

  WsClient worker;
  ASSERT_TRUE(ConnectWorker(&worker, kWorkerTokenA));
  ASSERT_TRUE(worker.Send("{\"type\":\"events\",\"events\":[]}"));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "code"), "not_registered");

  ASSERT_TRUE(worker.Send("{\"type\":\"hello\",\"protocol_version\":1}"));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "code"), "invalid_hello");

  ASSERT_TRUE(worker.Send(MakeHello("machine-a")));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "welcome");

  ASSERT_TRUE(worker.Send(MakeHello("machine-a")));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "code"), "unexpected_message");
}

TEST_F(HubBlackBoxTest, UiStreamFansOutToMultipleSubscribers) {
  const std::string cookie_a = LoginCookie();
  const std::string cookie_b = LoginCookie();
  ASSERT_FALSE(cookie_a.empty());
  ASSERT_FALSE(cookie_b.empty());
  ASSERT_NE(cookie_a, cookie_b);

  WsClient ui_a;
  WsClient ui_b;
  ASSERT_TRUE(ConnectUi(&ui_a, cookie_a));
  ASSERT_TRUE(ConnectUi(&ui_b, cookie_b));

  WsClient worker;
  ASSERT_TRUE(ConnectWorker(&worker, kWorkerTokenB));
  ASSERT_TRUE(worker.Send(MakeHello("machine-b")));
  std::string frame;
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "welcome");
  ASSERT_TRUE(ui_a.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "machine");
  ASSERT_TRUE(ui_b.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "machine");

  ASSERT_TRUE(worker.Send(MakeEvents("s9", {{1, "tool_call"}})));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(IntField(ParseObject(frame), "acked_seq"), 1);

  ASSERT_TRUE(ui_a.Recv(&frame));
  const boost::json::object ui_a_frame = ParseObject(frame);
  ASSERT_TRUE(ui_b.Recv(&frame));
  const boost::json::object ui_b_frame = ParseObject(frame);
  for (const boost::json::object* notification :
       {&ui_a_frame, &ui_b_frame}) {
    EXPECT_EQ(StringField(*notification, "type"), "event");
    EXPECT_EQ(StringField(*notification, "machine_id"), "machine-b");
    EXPECT_EQ(StringField(*notification, "session_id"), "s9");
    EXPECT_EQ(IntField(*notification, "seq"), 1);
  }
}

TEST_F(HubBlackBoxTest, LedgerPersistsAcrossRestart) {
  WsClient worker;
  ASSERT_TRUE(ConnectWorker(&worker, kWorkerTokenA));
  ASSERT_TRUE(worker.Send(MakeHello("machine-a")));
  std::string frame;
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "welcome");

  ASSERT_TRUE(worker.Send(MakeEvents("s1", {{1, "tool_call"}})));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(IntField(ParseObject(frame), "acked_seq"), 1);

  const int exit_code = process_.Stop(true);
#ifndef _WIN32
  EXPECT_EQ(exit_code, 0);
#else
  (void)exit_code;
#endif

  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error)) << error;

  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());

  HttpResponse response;
  ASSERT_TRUE(GetApi(cookie, "/api/machines", &response));
  const boost::json::array machines = ParseArray(response.body);
  ASSERT_EQ(machines.size(), 1u);
  EXPECT_EQ(StringField(machines[0].as_object(), "machine_id"), "machine-a");

  ASSERT_TRUE(GetApi(cookie, "/api/events", &response));
  const boost::json::array events = ParseArray(response.body);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(IntField(events[0].as_object(), "seq"), 1);

  ASSERT_TRUE(GetApi(cookie, "/api/sessions", &response));
  const boost::json::array sessions = ParseArray(response.body);
  ASSERT_EQ(sessions.size(), 1u);
  EXPECT_EQ(IntField(sessions[0].as_object(), "acked_seq"), 1);
}

TEST_F(HubBlackBoxTest, ManagedSessionSchemaV8MigrationDefaults) {
  // Create a current database with the real hub, then reshape it into the
  // v8 schema and seed rows that predate adapter/capability metadata.
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error)) << error;
  process_.Stop(false);

  const std::string legacy_sql = R"SQL(
ALTER TABLE managed_sessions DROP COLUMN resume_history_session_id;
ALTER TABLE managed_sessions DROP COLUMN capabilities_json;
ALTER TABLE managed_sessions DROP COLUMN adapter;
PRAGMA user_version = 8;
INSERT INTO machines (machine_id, display_name, first_seen_ms, last_seen_ms)
VALUES ('legacy-machine', 'Legacy', 1000, 1000);
INSERT INTO workspaces (id, machine_id, kind, repo, base_ref, branch,
                        head_commit, state, created_at_ms, updated_at_ms)
VALUES (10, 'legacy-machine', 'git', 'demo', 'main', 'agent/legacy-1',
        '', 'ready', 1000, 1000);
INSERT INTO managed_sessions (session_id, machine_id, connection_id,
                              workspace_id, runtime,
                              runtime_protocol_version, agent_name,
                              agent_version, state, active_turn_id,
                              created_at_ms, updated_at_ms, closed_at_ms,
                              error_code, error_message)
VALUES ('legacy-session', 'legacy-machine', '', 10, 'legacy-runtime', 1,
        'old-agent', '0.1', 'closed', '', 1000, 2000, 3000, '', '');
INSERT INTO sessions (machine_id, session_id, runtime, label, working_dir,
                      state, last_event_ms, acked_seq, reported_tokens)
VALUES ('legacy-machine', 'legacy-observed', 'pi', 'old attach', '',
        'active', 1500, 1, 0);
INSERT INTO tasks (id, title, goal, repo, base_ref, branch,
                   required_capabilities_json, path_scope_json,
                   execution_mode, attach_code_hash, state, owner_machine,
                   owner_session, created_at_ms, updated_at_ms,
                   pull_request_json)
VALUES (1, 'Old managed task', 'goal', 'demo', 'main', 'agent/legacy-1',
        '[]', '["src/**"]', 'managed', '', 'done', 'legacy-machine',
        'legacy-session', 1000, 2000, '');
INSERT INTO tasks (id, title, goal, repo, base_ref, branch,
                   required_capabilities_json, path_scope_json,
                   execution_mode, attach_code_hash, state, owner_machine,
                   owner_session, created_at_ms, updated_at_ms,
                   pull_request_json)
VALUES (2, 'Old attach task', 'goal', 'demo', 'main', '',
        '[]', '["src/**"]', 'attach', '', 'pending', '', '',
        1000, 2000, '');
)SQL";
  ASSERT_TRUE(ExecSqlite(db_path_, legacy_sql, &error)) << error;
  std::int64_t version = 0;
  ASSERT_TRUE(QuerySqliteInt64(db_path_, "PRAGMA user_version;", &version,
                               &error))
      << error;
  ASSERT_EQ(version, 8);

  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  ASSERT_TRUE(StartHub(port_, &error))
      << error << "\n" << ReadFileOrEmpty(log_path_);
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());

  boost::json::value session_value;
  ASSERT_TRUE(GetApiJson(cookie,
                         "/api/managed-sessions/legacy-session",
                         &session_value));
  ASSERT_TRUE(session_value.is_object());
  const boost::json::object& session = session_value.as_object();
  EXPECT_EQ(StringField(session, "state"), "closed");
  EXPECT_EQ(StringField(session, "adapter"), "acp-managed");
  const boost::json::object session_caps =
      ObjectField(session, "capabilities");
  EXPECT_TRUE(BoolField(session_caps, "view_events"));
  EXPECT_TRUE(BoolField(session_caps, "can_prompt"));
  EXPECT_TRUE(BoolField(session_caps, "can_cancel"));
  EXPECT_TRUE(BoolField(session_caps, "can_close"));
  EXPECT_TRUE(BoolField(session_caps, "streaming_items"));
  EXPECT_TRUE(BoolField(session_caps, "permission_gates"));
  EXPECT_TRUE(BoolField(session_caps, "workspace_files"));
  EXPECT_TRUE(BoolField(session_caps, "workspace_git"));
  EXPECT_TRUE(BoolField(session_caps, "workspace_remove"));
  EXPECT_FALSE(BoolField(session_caps, "inbox_messages"));
  EXPECT_FALSE(BoolField(session_caps, "resume_history"));
  EXPECT_EQ(session.if_contains("resume_history_session_id"), nullptr);

  boost::json::value observed_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/sessions", &observed_value));
  ASSERT_TRUE(observed_value.is_array());
  const boost::json::object* observed = nullptr;
  for (const boost::json::value& item : observed_value.get_array()) {
    ASSERT_TRUE(item.is_object());
    if (StringFieldOrEmpty(item.as_object(), "session_id") ==
        "legacy-observed") {
      observed = &item.as_object();
      break;
    }
  }
  ASSERT_NE(observed, nullptr);
  EXPECT_EQ(StringField(*observed, "adapter"), "external-attach");
  const boost::json::object observed_caps =
      ObjectField(*observed, "capabilities");
  EXPECT_TRUE(BoolField(observed_caps, "view_events"));
  EXPECT_TRUE(BoolField(observed_caps, "inbox_messages"));
  EXPECT_FALSE(BoolField(observed_caps, "can_prompt"));
  EXPECT_FALSE(BoolField(observed_caps, "streaming_items"));
  EXPECT_FALSE(BoolField(observed_caps, "workspace_files"));

  boost::json::value tasks_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/tasks", &tasks_value));
  ASSERT_TRUE(tasks_value.is_array());
  ASSERT_EQ(tasks_value.get_array().size(), 2u);
  const boost::json::object* managed_task = nullptr;
  const boost::json::object* attach_task = nullptr;
  for (const boost::json::value& item : tasks_value.get_array()) {
    ASSERT_TRUE(item.is_object());
    const boost::json::object& task = item.as_object();
    if (IntField(task, "id") == 1) {
      managed_task = &task;
    } else if (IntField(task, "id") == 2) {
      attach_task = &task;
    }
  }
  ASSERT_NE(managed_task, nullptr);
  ASSERT_NE(attach_task, nullptr);
  const boost::json::object managed_caps =
      ObjectField(*managed_task, "capabilities");
  EXPECT_FALSE(BoolField(managed_caps, "can_cancel"));
  EXPECT_TRUE(BoolField(managed_caps, "can_prompt"));
  EXPECT_FALSE(BoolField(managed_caps, "attach_code"));
  EXPECT_TRUE(BoolField(managed_caps, "can_create_pr"));
  EXPECT_FALSE(BoolField(managed_caps, "can_refresh_pr"));
  EXPECT_TRUE(BoolField(managed_caps, "can_export_checkpoint"));
  EXPECT_TRUE(BoolField(managed_caps, "can_open_session"));
  EXPECT_TRUE(BoolField(managed_caps, "workspace_files"));
  EXPECT_TRUE(BoolField(managed_caps, "workspace_git"));
  EXPECT_TRUE(BoolField(managed_caps, "workspace_remove"));
  EXPECT_FALSE(BoolField(managed_caps, "inbox_messages"));
  const boost::json::object attach_caps =
      ObjectField(*attach_task, "capabilities");
  EXPECT_TRUE(BoolField(attach_caps, "can_cancel"));
  EXPECT_FALSE(BoolField(attach_caps, "can_prompt"));
  EXPECT_TRUE(BoolField(attach_caps, "attach_code"));
  EXPECT_FALSE(BoolField(attach_caps, "can_create_pr"));
  EXPECT_FALSE(BoolField(attach_caps, "can_refresh_pr"));
  EXPECT_FALSE(BoolField(attach_caps, "can_export_checkpoint"));
  EXPECT_FALSE(BoolField(attach_caps, "can_open_session"));
  EXPECT_FALSE(BoolField(attach_caps, "workspace_files"));
  EXPECT_FALSE(BoolField(attach_caps, "workspace_git"));
  EXPECT_FALSE(BoolField(attach_caps, "workspace_remove"));
  EXPECT_TRUE(BoolField(attach_caps, "inbox_messages"));

  boost::json::value detail_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/tasks/1", &detail_value));
  ASSERT_TRUE(detail_value.is_object());
  const boost::json::object& detail = detail_value.as_object();
  EXPECT_TRUE(BoolField(ObjectField(detail, "capabilities"), "can_prompt"));
  const boost::json::object linked_session =
      ObjectField(detail, "session");
  EXPECT_EQ(StringField(linked_session, "adapter"), "acp-managed");
  EXPECT_TRUE(BoolField(ObjectField(linked_session, "capabilities"),
                        "workspace_files"));

  process_.Stop(false);
  std::int64_t migrated_version = 0;
  ASSERT_TRUE(QuerySqliteInt64(db_path_, "PRAGMA user_version;",
                               &migrated_version, &error))
      << error;
  EXPECT_EQ(migrated_version, 10);
}

TEST_F(HubBlackBoxTest, CorrelationIdsAreEchoed) {
  WsClient worker;
  ASSERT_TRUE(ConnectWorker(&worker, kWorkerTokenA));
  ASSERT_TRUE(worker.Send(MakeHello("machine-a", 2, "hello-1")));
  std::string frame;
  ASSERT_TRUE(worker.Recv(&frame));
  boost::json::object welcome = ParseObject(frame);
  EXPECT_EQ(StringField(welcome, "type"), "welcome");
  EXPECT_EQ(StringField(welcome, "correlation_id"), "hello-1");

  ASSERT_TRUE(worker.Send(MakeEvents("s1", {{1, "tool_call"}}, "events-1")));
  ASSERT_TRUE(worker.Recv(&frame));
  boost::json::object ack = ParseObject(frame);
  EXPECT_EQ(StringField(ack, "type"), "cursor_ack");
  EXPECT_EQ(StringField(ack, "correlation_id"), "events-1");

  ASSERT_TRUE(worker.Send(
      "{\"type\":\"mystery\",\"correlation_id\":\"unknown-1\"}"));
  ASSERT_TRUE(worker.Recv(&frame));
  boost::json::object unknown = ParseObject(frame);
  EXPECT_EQ(StringField(unknown, "code"), "unknown_type");
  EXPECT_EQ(StringField(unknown, "correlation_id"), "unknown-1");

  ASSERT_TRUE(worker.Send(
      "{\"type\":\"events\",\"correlation_id\":\"bad-events-1\"}"));
  ASSERT_TRUE(worker.Recv(&frame));
  boost::json::object invalid = ParseObject(frame);
  EXPECT_EQ(StringField(invalid, "code"), "invalid_events");
  EXPECT_EQ(StringField(invalid, "correlation_id"), "bad-events-1");

  ASSERT_TRUE(worker.Send("{\"type\":\"heartbeat\",\"correlation_id\":7}"));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "code"),
            "invalid_correlation_id");
}

TEST_F(HubBlackBoxTest, EventsSearchAndFilters) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient worker_a;
  ASSERT_TRUE(ConnectWorker(&worker_a, kWorkerTokenA));
  ASSERT_TRUE(worker_a.Send(MakeHello("machine-a")));
  std::string frame;
  ASSERT_TRUE(worker_a.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "welcome");

  ASSERT_TRUE(worker_a.Send(MakeEventsWithNotes(
      "s1", {{1, "tool_call", "alpha needle"},
             {2, "command_error", "beta failure"}})));
  ASSERT_TRUE(worker_a.Recv(&frame));
  EXPECT_EQ(IntField(ParseObject(frame), "acked_seq"), 2);

  WsClient worker_b;
  ASSERT_TRUE(ConnectWorker(&worker_b, kWorkerTokenB));
  ASSERT_TRUE(worker_b.Send(MakeHello("machine-b")));
  ASSERT_TRUE(worker_b.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "welcome");
  ASSERT_TRUE(worker_b.Send(
      MakeEventsWithNotes("s2", {{1, "tool_call", "alpha gamma"}})));
  ASSERT_TRUE(worker_b.Recv(&frame));
  EXPECT_EQ(IntField(ParseObject(frame), "acked_seq"), 1);

  HttpResponse response;
  // Full-text search matches payload text.
  ASSERT_TRUE(GetApi(cookie, "/api/events?q=needle", &response));
  ASSERT_EQ(response.status, 200u);
  boost::json::array events = ParseArray(response.body);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(StringField(events[0].as_object(), "session_id"), "s1");
  EXPECT_EQ(IntField(events[0].as_object(), "seq"), 1);

  // Multiple whitespace-separated terms are combined with AND.
  ASSERT_TRUE(GetApi(cookie, "/api/events?q=alpha%20gamma", &response));
  ASSERT_EQ(response.status, 200u);
  events = ParseArray(response.body);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(StringField(events[0].as_object(), "machine_id"), "machine-b");

  // event_type is indexed too.
  ASSERT_TRUE(GetApi(cookie, "/api/events?q=command_error", &response));
  ASSERT_EQ(response.status, 200u);
  events = ParseArray(response.body);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(IntField(events[0].as_object(), "seq"), 2);

  // Combined machine filter and search.
  ASSERT_TRUE(GetApi(cookie, "/api/events?machine_id=machine-a&q=alpha",
                     &response));
  ASSERT_EQ(response.status, 200u);
  events = ParseArray(response.body);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(StringField(events[0].as_object(), "session_id"), "s1");

  // Session filter.
  ASSERT_TRUE(GetApi(cookie, "/api/events?session_id=s2", &response));
  ASSERT_EQ(response.status, 200u);
  events = ParseArray(response.body);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(StringField(events[0].as_object(), "machine_id"), "machine-b");

  // Task filter matches only events owned by that task's session.
  ASSERT_TRUE(GetApi(cookie, "/api/events?task_id=99", &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_TRUE(ParseArray(response.body).empty());

  // Limit and input validation.
  ASSERT_TRUE(GetApi(cookie, "/api/events?limit=1", &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(ParseArray(response.body).size(), 1u);

  ASSERT_TRUE(GetApi(cookie, "/api/events?limit=0", &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_query");
  ASSERT_TRUE(GetApi(cookie, "/api/events?task_id=0", &response));
  EXPECT_EQ(response.status, 400u);
}

TEST_F(HubBlackBoxTest,
       EventRetentionPrunesOldEventsAcrossFtsAndPreservesSession) {
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--event-retention-ms", "1000",
                        "--token-budget-tokens", "100"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient worker;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker, kWorkerTokenA, "machine-a"));
  std::string frame;
  boost::json::object stale_usage;
  stale_usage["total_tokens"] = 60;
  stale_usage["note"] = "stale needle";
  ASSERT_TRUE(worker.Send(
      MakeEventFrame("s-retention", 1, "usage", stale_usage)));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "cursor_ack");
  EXPECT_EQ(IntField(ParseObject(frame), "acked_seq"), 1);

  boost::json::array events;
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "s-retention", 1,
                            std::chrono::seconds(2), &events));
  HttpResponse response;
  ASSERT_TRUE(GetApi(cookie, "/api/events?q=stale", &response));
  ASSERT_EQ(response.status, 200u);
  ASSERT_EQ(ParseArray(response.body).size(), 1u);

  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "s-retention", 0,
                            std::chrono::seconds(6)))
      << ReadFileOrEmpty(log_path_);
  ASSERT_TRUE(GetApi(cookie, "/api/events?q=stale", &response));
  EXPECT_EQ(response.status, 200u);
  EXPECT_TRUE(ParseArray(response.body).empty());

  // Replaying a pruned sequence stays acknowledged and does not resurrect
  // the event or double-count its usage.
  ASSERT_TRUE(worker.Send(
      MakeEventFrame("s-retention", 1, "usage", stale_usage)));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "cursor_ack");
  EXPECT_EQ(IntField(ParseObject(frame), "acked_seq"), 1);
  ASSERT_TRUE(GetApi(cookie, "/api/events?q=stale", &response));
  EXPECT_TRUE(ParseArray(response.body).empty());

  boost::json::object fresh_usage;
  fresh_usage["total_tokens"] = 50;
  fresh_usage["note"] = "fresh survivor";
  ASSERT_TRUE(worker.Send(
      MakeEventFrame("s-retention", 2, "usage", fresh_usage)));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "cursor_ack");
  EXPECT_EQ(IntField(ParseObject(frame), "acked_seq"), 2);
  boost::json::array fresh_events;
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "s-retention", 1,
                            std::chrono::seconds(2), &fresh_events));
  ASSERT_EQ(fresh_events.size(), 1u);
  const boost::json::object fresh = fresh_events[0].as_object();
  EXPECT_EQ(IntField(fresh, "seq"), 2);
  const boost::json::object* fresh_payload = EventPayload(fresh);
  ASSERT_NE(fresh_payload, nullptr);
  EXPECT_EQ(StringFieldOrEmpty(*fresh_payload, "note"), "fresh survivor");
  ASSERT_TRUE(GetApi(cookie, "/api/events?q=fresh", &response));
  EXPECT_EQ(response.status, 200u);
  const boost::json::array fresh_search = ParseArray(response.body);
  ASSERT_EQ(fresh_search.size(), 1u);
  EXPECT_EQ(IntField(fresh_search[0].as_object(), "seq"), 2);

  boost::json::object budget_alert;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [](const boost::json::object& alert) {
        return HasStringField(alert, "type", "token_budget_exceeded") &&
               HasStringField(alert, "state", "active") &&
               HasStringField(alert, "session_id", "s-retention");
      },
      std::chrono::seconds(2), &budget_alert));
  const boost::json::object budget_details =
      ObjectField(budget_alert, "details");
  EXPECT_EQ(IntField(budget_details, "token_budget_tokens"), 100);
  EXPECT_EQ(IntField(budget_details, "reported_tokens"), 110);
  EXPECT_EQ(IntField(budget_details, "event_tokens"), 50);
  EXPECT_EQ(IntField(budget_details, "event_seq"), 2);
  const std::int64_t alert_id = IntField(budget_alert, "id");
  EXPECT_EQ(IntField(budget_alert, "trigger_count"), 1);

  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "s-retention", 0,
                            std::chrono::seconds(6)))
      << ReadFileOrEmpty(log_path_);
  for (const char* query : {"/api/events?q=stale", "/api/events?q=fresh"}) {
    ASSERT_TRUE(GetApi(cookie, query, &response));
    ASSERT_EQ(response.status, 200u);
    EXPECT_TRUE(ParseArray(response.body).empty()) << query;
  }
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [alert_id](const boost::json::object& alert) {
        return IntField(alert, "id") == alert_id &&
               HasStringField(alert, "state", "active");
      },
      std::chrono::seconds(2)));
  boost::json::value sessions_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/sessions", &sessions_value));
  ASSERT_TRUE(sessions_value.is_array());
  bool found_session = false;
  for (const boost::json::value& item : sessions_value.get_array()) {
    if (!item.is_object()) {
      continue;
    }
    const boost::json::object& session = item.as_object();
    if (StringFieldOrEmpty(session, "machine_id") != "machine-a" ||
        StringFieldOrEmpty(session, "session_id") != "s-retention") {
      continue;
    }
    found_session = true;
    EXPECT_EQ(StringField(session, "state"), "active");
    EXPECT_EQ(IntField(session, "acked_seq"), 2);
    EXPECT_GT(IntField(session, "last_event_ms"), 0);
  }
  EXPECT_TRUE(found_session);
}

TEST_F(HubBlackBoxTest, EventRetentionKeepsCheckpointsAndRunningTask) {
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--event-retention-ms", "4000"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  std::int64_t task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Retention task", "demo", {}, {"src/**"},
                         &task_id));
  WsClient worker;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker, kWorkerTokenA, "machine-a"));
  ASSERT_TRUE(ClaimAndStart(&worker, task_id, "handoff-s"));
  std::string frame;
  ASSERT_TRUE(worker.Send(MakeEventsWithNotes(
      "handoff-s", {{1, "message", "checkpoint source"}})));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(IntField(ParseObject(frame), "acked_seq"), 1);

  HttpResponse post_response;
  bool post_ok = false;
  std::thread export_thread([&]() {
    post_ok = PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_id) +
                          "/checkpoint",
                      "{\"system_prompt\":\"keep\"}", &post_response);
  });
  std::string export_frame;
  const bool got_export = worker.Recv(&export_frame);
  std::string export_type;
  std::string export_correlation;
  std::size_t export_event_count = 0;
  bool sent_export = false;
  if (got_export) {
    const boost::json::object export_request = ParseObject(export_frame);
    export_type = StringFieldOrEmpty(export_request, "type");
    export_correlation = StringFieldOrEmpty(export_request, "correlation_id");
    const boost::json::value* events = export_request.if_contains("events");
    if (events != nullptr && events->is_array()) {
      export_event_count = events->get_array().size();
    }
    boost::json::object checkpoint;
    checkpoint["version"] = 1;
    checkpoint["task_id"] = task_id;
    checkpoint["source_machine"] = "machine-a";
    boost::json::array messages;
    boost::json::object message;
    message["role"] = "user";
    message["content"] = "retained checkpoint";
    messages.push_back(std::move(message));
    checkpoint["messages"] = std::move(messages);
    checkpoint["files_touched"] = boost::json::array{};
    const std::string note = "retention checkpoint note";
    checkpoint["dropped_fields_note"] = note;
    sent_export = worker.Send(protocol::BuildCheckpointExported(
        checkpoint, note, export_correlation));
  } else {
    worker.Close();
  }
  export_thread.join();
  ASSERT_TRUE(got_export) << ReadFileOrEmpty(log_path_);
  EXPECT_EQ(export_type, "checkpoint_export_request");
  ASSERT_FALSE(export_correlation.empty());
  EXPECT_EQ(export_event_count, 1u);
  ASSERT_TRUE(sent_export);
  ASSERT_TRUE(post_ok);
  ASSERT_EQ(post_response.status, 200u) << post_response.body;
  const boost::json::object checkpoint_json =
      ObjectField(ParseObject(post_response.body), "checkpoint");
  const std::int64_t checkpoint_id = IntField(checkpoint_json, "id");
  ASSERT_GT(checkpoint_id, 0);

  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "handoff-s", 0,
                            std::chrono::seconds(10)))
      << ReadFileOrEmpty(log_path_);
  boost::json::value checkpoints_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/checkpoints", &checkpoints_value));
  ASSERT_TRUE(checkpoints_value.is_array());
  bool found_checkpoint = false;
  for (const boost::json::value& item : checkpoints_value.get_array()) {
    if (item.is_object() &&
        IntField(item.as_object(), "id") == checkpoint_id) {
      found_checkpoint = true;
      EXPECT_EQ(IntField(item.as_object(), "task_id"), task_id);
    }
  }
  EXPECT_TRUE(found_checkpoint);
  boost::json::value tasks_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/tasks", &tasks_value));
  ASSERT_TRUE(tasks_value.is_array());
  bool found_task = false;
  for (const boost::json::value& item : tasks_value.get_array()) {
    if (item.is_object() && IntField(item.as_object(), "id") == task_id) {
      found_task = true;
      EXPECT_EQ(StringField(item.as_object(), "state"), "running");
    }
  }
  EXPECT_TRUE(found_task);
}

TEST_F(HubBlackBoxTest, EventRetentionZeroDisablesPruning) {
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--event-retention-ms", "0"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient worker;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker, kWorkerTokenA, "machine-a"));
  std::string frame;
  ASSERT_TRUE(worker.Send(MakeEventsWithNotes(
      "s-disabled", {{1, "tool_call", "disabled retention"}})));
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(IntField(ParseObject(frame), "acked_seq"), 1);

  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  HttpResponse response;
  ASSERT_TRUE(GetApi(cookie,
                     "/api/events?limit=500&machine_id=machine-a"
                     "&session_id=s-disabled",
                     &response));
  ASSERT_EQ(response.status, 200u);
  const boost::json::array events = ParseArray(response.body);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(IntField(events[0].as_object(), "seq"), 1);
  ASSERT_TRUE(GetApi(cookie, "/api/events?q=disabled", &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(ParseArray(response.body).size(), 1u);
}

TEST_F(HubBlackBoxTest, MessageRetentionPrunesConsumedMessagesOnly) {
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--message-retention-ms", "2000"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  HttpResponse response;
  auto post_message = [&](const std::string& machine,
                          const std::string& session,
                          const std::string& body,
                          std::int64_t* message_id) {
    boost::json::object payload;
    payload["target_machine_id"] = machine;
    payload["target_session_id"] = session;
    payload["body"] = body;
    if (!PostApi(cookie, "/api/messages", protocol::SerializeJson(payload),
                 &response) ||
        response.status != 200u) {
      return false;
    }
    const boost::json::object envelope = ParseObject(response.body);
    *message_id = IntField(ObjectField(envelope, "message"), "id");
    return *message_id > 0;
  };

  const std::string auth = std::string("Bearer ") + kIngestToken;
  auto ack_message = [&](const std::string& session,
                         std::int64_t message_id) {
    boost::json::object ack_body;
    ack_body["session_id"] = session;
    ack_body["message_id"] = message_id;
    HttpResponse ack_response;
    return HttpRequest(worker_ingest_port_, "POST", "/inbox/ack",
                       protocol::SerializeJson(ack_body),
                       {{"Authorization", auth},
                        {"Content-Type", "application/json"}},
                       &ack_response) &&
           ack_response.status == 200u;
  };

  std::int64_t consumed_id = 0;
  ASSERT_TRUE(post_message("machine-a", "retention-session",
                           "consumed old", &consumed_id));
  ASSERT_TRUE(WaitForMessageState(cookie, consumed_id, "delivered",
                                  std::chrono::seconds(5)));
  ASSERT_TRUE(ack_message("retention-session", consumed_id));
  ASSERT_TRUE(WaitForMessageState(cookie, consumed_id, "consumed",
                                  std::chrono::seconds(2)));

  std::int64_t delivered_id = 0;
  ASSERT_TRUE(post_message("machine-a", "retention-session",
                           "delivered survivor", &delivered_id));
  ASSERT_TRUE(WaitForMessageState(cookie, delivered_id, "delivered",
                                  std::chrono::seconds(5)));
  WsClient worker_b;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_b, kWorkerTokenB,
                                       "machine-b"));
  std::int64_t queued_id = 0;
  ASSERT_TRUE(post_message("machine-b", "offline-session",
                           "queued survivor", &queued_id));
  ASSERT_TRUE(WaitForMessageState(cookie, queued_id, "queued",
                                  std::chrono::seconds(2)));

  ASSERT_TRUE(WaitForMessageAbsent(cookie, consumed_id,
                                   std::chrono::seconds(6)))
      << ReadFileOrEmpty(log_path_);
  boost::json::object delivered_survivor;
  ASSERT_TRUE(WaitForMessageState(cookie, delivered_id, "delivered",
                                  std::chrono::seconds(1),
                                  &delivered_survivor));
  EXPECT_EQ(StringField(delivered_survivor, "body"),
            "delivered survivor");
  boost::json::object queued_survivor;
  ASSERT_TRUE(WaitForMessageState(cookie, queued_id, "queued",
                                  std::chrono::seconds(1),
                                  &queued_survivor));
  EXPECT_EQ(StringField(queued_survivor, "body"), "queued survivor");

  std::int64_t fresh_consumed_id = 0;
  ASSERT_TRUE(post_message("machine-a", "retention-session",
                           "fresh consumed", &fresh_consumed_id));
  ASSERT_TRUE(WaitForMessageState(cookie, fresh_consumed_id, "delivered",
                                  std::chrono::seconds(5)));
  ASSERT_TRUE(ack_message("retention-session", fresh_consumed_id));
  ASSERT_TRUE(WaitForMessageState(cookie, fresh_consumed_id, "consumed",
                                  std::chrono::seconds(2)));
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  boost::json::object fresh_consumed;
  ASSERT_TRUE(WaitForMessageState(cookie, fresh_consumed_id, "consumed",
                                  std::chrono::seconds(1),
                                  &fresh_consumed));
  EXPECT_EQ(StringField(fresh_consumed, "body"), "fresh consumed");
  ASSERT_TRUE(WaitForMessageState(cookie, delivered_id, "delivered",
                                  std::chrono::seconds(1)));
  ASSERT_TRUE(WaitForMessageState(cookie, queued_id, "queued",
                                  std::chrono::seconds(1)));
}

TEST_F(HubBlackBoxTest, MessageRetentionZeroDisablesPruning) {
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--message-retention-ms", "0"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  boost::json::object payload;
  payload["target_machine_id"] = "machine-a";
  payload["target_session_id"] = "disabled-retention-session";
  payload["body"] = "do not prune";
  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie, "/api/messages",
                      protocol::SerializeJson(payload), &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const std::int64_t message_id = IntField(
      ObjectField(ParseObject(response.body), "message"), "id");
  ASSERT_GT(message_id, 0);
  ASSERT_TRUE(WaitForMessageState(cookie, message_id, "delivered",
                                  std::chrono::seconds(5)));
  boost::json::object ack_body;
  ack_body["session_id"] = "disabled-retention-session";
  ack_body["message_id"] = message_id;
  ASSERT_TRUE(HttpRequest(
      worker_ingest_port_, "POST", "/inbox/ack",
      protocol::SerializeJson(ack_body),
      {{"Authorization", std::string("Bearer ") + kIngestToken},
       {"Content-Type", "application/json"}},
      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForMessageState(cookie, message_id, "consumed",
                                  std::chrono::seconds(2)));

  std::this_thread::sleep_for(std::chrono::milliseconds(1600));
  boost::json::object retained;
  ASSERT_TRUE(WaitForMessageState(cookie, message_id, "consumed",
                                  std::chrono::seconds(1), &retained));
  EXPECT_EQ(StringField(retained, "body"), "do not prune");
}

TEST_F(HubBlackBoxTest, SessionItemRetentionPrunesTerminalSessionsOnly) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--session-item-retention-ms", "1000"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker("success"));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));

  auto item_count = [&](const std::string& session_id,
                        std::size_t* count) {
    boost::json::object page;
    if (!GetSessionItems(cookie, session_id, 0, 200, &page)) {
      return false;
    }
    const boost::json::value* items = page.if_contains("items");
    if (items == nullptr || !items->is_array()) {
      return false;
    }
    *count = items->get_array().size();
    return true;
  };

  HttpResponse response;
  std::string active_session;
  ASSERT_TRUE(CreateScratchManagedSession(cookie, &active_session));
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + active_session + "/prompt",
                      R"({"prompt":"stay active"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForSessionIdleAndItems(cookie, active_session, 1,
                                         std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  std::size_t active_count = 0;
  ASSERT_TRUE(item_count(active_session, &active_count));
  ASSERT_GT(active_count, 0u);

  std::string closed_session;
  ASSERT_TRUE(CreateScratchManagedSession(cookie, &closed_session));
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + closed_session + "/prompt",
                      R"({"prompt":"close me"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForSessionIdleAndItems(cookie, closed_session, 1,
                                         std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  std::size_t closed_count = 0;
  ASSERT_TRUE(item_count(closed_session, &closed_count));
  ASSERT_GT(closed_count, 0u);
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + closed_session + "/close",
                      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForManagedSessionState(cookie, closed_session, "closed",
                                         std::chrono::seconds(5)));

  bool closed_pruned = false;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(6);
  while (std::chrono::steady_clock::now() < deadline) {
    std::size_t count = 0;
    if (item_count(closed_session, &count) && count == 0) {
      closed_pruned = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
  ASSERT_TRUE(closed_pruned) << ReadFileOrEmpty(log_path_);

  std::size_t active_after = 0;
  ASSERT_TRUE(item_count(active_session, &active_after));
  EXPECT_EQ(active_after, active_count);
  EXPECT_TRUE(WaitForManagedSessionState(cookie, active_session, "idle",
                                         std::chrono::seconds(1)));

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + active_session + "/close",
                      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForManagedSessionState(cookie, active_session, "closed",
                                         std::chrono::seconds(5)));
  bool active_pruned = false;
  const auto active_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(6);
  while (std::chrono::steady_clock::now() < active_deadline) {
    std::size_t count = 0;
    if (item_count(active_session, &count) && count == 0) {
      active_pruned = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
  EXPECT_TRUE(active_pruned) << ReadFileOrEmpty(log_path_);
}

TEST_F(HubBlackBoxTest, SessionItemRetentionZeroDisablesPruning) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--session-item-retention-ms", "0"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker("success"));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));
  std::string session_id;
  ASSERT_TRUE(CreateScratchManagedSession(cookie, &session_id));
  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"keep items"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForSessionIdleAndItems(cookie, session_id, 1,
                                         std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/close",
                      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForManagedSessionState(cookie, session_id, "closed",
                                         std::chrono::seconds(5)));
  std::this_thread::sleep_for(std::chrono::milliseconds(2200));
  boost::json::object page;
  ASSERT_TRUE(GetSessionItems(cookie, session_id, 0, 200, &page));
  EXPECT_GT(page.at("items").as_array().size(), 0u);
}

TEST_F(HubBlackBoxTest, AlertRetentionPrunesResolvedAlertsOnly) {
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--alert-retention-ms", "2000",
                        "--session-stuck-ms", "200",
                        "--heartbeat-lost-ms", "86400000"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient worker;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker, kWorkerTokenA, "machine-a"));
  auto send_event = [&worker](const std::string& session, std::int64_t seq) {
    boost::json::object payload;
    payload["note"] = "alert retention";
    boost::json::object ack;
    if (!RequestJson(
            &worker, MakeEventFrame(session, seq, "tool_call", payload),
            &ack)) {
      return false;
    }
    return StringField(ack, "type") == "cursor_ack";
  };
  auto alert_matches = [](const std::string& session, const char* state) {
    return [session, state](const boost::json::object& alert) {
      return HasStringField(alert, "type", "session_stuck") &&
             HasStringField(alert, "state", state) &&
             HasStringField(alert, "session_id", session);
    };
  };
  auto alert_id_matches = [](std::int64_t alert_id, const char* state) {
    return [alert_id, state](const boost::json::object& alert) {
      return IntField(alert, "id") == alert_id &&
             HasStringField(alert, "state", state);
    };
  };

  ASSERT_TRUE(send_event("active-session", 1));
  boost::json::object active_alert;
  ASSERT_TRUE(WaitForAlert(cookie,
                           alert_matches("active-session", "active"),
                           std::chrono::seconds(3), &active_alert));
  const std::int64_t active_id = IntField(active_alert, "id");

  ASSERT_TRUE(send_event("old-session", 1));
  boost::json::object old_alert;
  ASSERT_TRUE(WaitForAlert(cookie, alert_matches("old-session", "active"),
                           std::chrono::seconds(3), &old_alert));
  const std::int64_t old_id = IntField(old_alert, "id");
  ASSERT_TRUE(send_event("old-session", 2));
  ASSERT_TRUE(WaitForAlert(cookie,
                           alert_id_matches(old_id, "resolved"),
                           std::chrono::seconds(2)));

  ASSERT_TRUE(WaitForAlertAbsent(cookie, old_id,
                                 std::chrono::seconds(6)))
      << ReadFileOrEmpty(log_path_);
  ASSERT_TRUE(WaitForAlert(cookie,
                           alert_id_matches(active_id, "active"),
                           std::chrono::seconds(2)));

  ASSERT_TRUE(send_event("fresh-session", 1));
  boost::json::object fresh_alert;
  ASSERT_TRUE(WaitForAlert(cookie, alert_matches("fresh-session", "active"),
                           std::chrono::seconds(3), &fresh_alert));
  const std::int64_t fresh_id = IntField(fresh_alert, "id");
  ASSERT_TRUE(send_event("fresh-session", 2));
  boost::json::object fresh_resolved;
  ASSERT_TRUE(WaitForAlert(cookie,
                           alert_id_matches(fresh_id, "resolved"),
                           std::chrono::seconds(2), &fresh_resolved));
  EXPECT_GT(IntField(fresh_resolved, "resolved_at_ms"), 0);

  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  boost::json::object fresh_survivor;
  ASSERT_TRUE(WaitForAlert(cookie,
                           alert_id_matches(fresh_id, "resolved"),
                           std::chrono::seconds(1), &fresh_survivor));
  EXPECT_GT(IntField(fresh_survivor, "resolved_at_ms"), 0);
  ASSERT_TRUE(WaitForAlert(cookie,
                           alert_id_matches(active_id, "active"),
                           std::chrono::seconds(1)));
}

TEST_F(HubBlackBoxTest, AlertRetentionZeroDisablesPruning) {
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--alert-retention-ms", "0",
                        "--session-stuck-ms", "200",
                        "--heartbeat-lost-ms", "86400000"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient worker;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker, kWorkerTokenA, "machine-a"));
  auto send_event = [&worker](const std::string& session, std::int64_t seq) {
    boost::json::object payload;
    payload["note"] = "disabled alert retention";
    boost::json::object ack;
    if (!RequestJson(
            &worker, MakeEventFrame(session, seq, "tool_call", payload),
            &ack)) {
      return false;
    }
    return StringField(ack, "type") == "cursor_ack";
  };
  ASSERT_TRUE(send_event("disabled-session", 1));
  boost::json::object stuck_alert;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [](const boost::json::object& alert) {
        return HasStringField(alert, "type", "session_stuck") &&
               HasStringField(alert, "state", "active") &&
               HasStringField(alert, "session_id", "disabled-session");
      },
      std::chrono::seconds(3), &stuck_alert));
  const std::int64_t alert_id = IntField(stuck_alert, "id");
  ASSERT_TRUE(send_event("disabled-session", 2));
  boost::json::object resolved_alert;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [alert_id](const boost::json::object& alert) {
        return IntField(alert, "id") == alert_id &&
               HasStringField(alert, "state", "resolved");
      },
      std::chrono::seconds(2), &resolved_alert));
  EXPECT_GT(IntField(resolved_alert, "resolved_at_ms"), 0);

  std::this_thread::sleep_for(std::chrono::milliseconds(2600));
  boost::json::object retained;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [alert_id](const boost::json::object& alert) {
        return IntField(alert, "id") == alert_id &&
               HasStringField(alert, "state", "resolved");
      },
      std::chrono::seconds(1), &retained));
  EXPECT_GT(IntField(retained, "resolved_at_ms"), 0);
}

TEST_F(HubBlackBoxTest, MachineRevocationDisconnectsAndPersists) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient worker;
  ASSERT_TRUE(ConnectWorker(&worker, kWorkerTokenA));
  ASSERT_TRUE(worker.Send(MakeHello("machine-a")));
  std::string frame;
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "welcome");

  HttpResponse response;
  ASSERT_TRUE(HttpRequest(port_, "POST", "/api/machines/machine-a/revoke",
                          "", {{"Cookie", "agent_hub_session=" + cookie}},
                          &response));
  ASSERT_EQ(response.status, 200u);
  const boost::json::object revoke_body = ParseObject(response.body);
  EXPECT_TRUE(BoolField(revoke_body, "ok"));
  EXPECT_TRUE(BoolField(revoke_body, "revoked"));

  // The active worker is told and disconnected.
  ASSERT_TRUE(worker.Recv(&frame)) << ReadFileOrEmpty(log_path_);
  const boost::json::object error = ParseObject(frame);
  EXPECT_EQ(StringField(error, "type"), "error");
  EXPECT_EQ(StringField(error, "code"), "machine_revoked");
  EXPECT_EQ(worker.RecvFrame(&frame),
            agent_hub::tests::WsRecvStatus::kClosed);

  // Revocation is visible in the machine snapshot.
  ASSERT_TRUE(GetApi(cookie, "/api/machines", &response));
  const boost::json::array machines = ParseArray(response.body);
  ASSERT_EQ(machines.size(), 1u);
  EXPECT_TRUE(BoolField(machines[0].as_object(), "revoked"));

  // The revoked token cannot reconnect (upgrade is rejected).
  WsClient rejected;
  EXPECT_FALSE(ConnectWorker(&rejected, kWorkerTokenA));

  // Unknown machine and missing auth are rejected.
  ASSERT_TRUE(HttpRequest(port_, "POST", "/api/machines/ghost/revoke", "",
                          {{"Cookie", "agent_hub_session=" + cookie}},
                          &response));
  EXPECT_EQ(response.status, 404u);
  ASSERT_TRUE(HttpRequest(port_, "POST", "/api/machines/machine-b/revoke",
                          "", {}, &response));
  EXPECT_EQ(response.status, 401u);

  // Revocation survives a hub restart.
#ifndef _WIN32
  const int exit_code = process_.Stop(true);
  EXPECT_EQ(exit_code, 0);
#else
  process_.Stop(false);
#endif
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error_text;
  ASSERT_TRUE(StartHub(port_, &error_text)) << error_text;
  const std::string restarted_cookie = LoginCookie();
  ASSERT_FALSE(restarted_cookie.empty());
  WsClient still_rejected;
  EXPECT_FALSE(ConnectWorker(&still_rejected, kWorkerTokenA));
  ASSERT_TRUE(GetApi(restarted_cookie, "/api/machines", &response));
  const boost::json::array restarted_machines = ParseArray(response.body);
  ASSERT_EQ(restarted_machines.size(), 1u);
  EXPECT_TRUE(BoolField(restarted_machines[0].as_object(), "revoked"));

  // Rotating the configured worker token via re-provisioning clears the
  // revocation flag and allows the machine to register again.
#ifndef _WIN32
  EXPECT_EQ(process_.Stop(true), 0);
#else
  process_.Stop(false);
#endif
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  constexpr char kRotatedTokenA[] = "worker-token-a-rotated";
  ASSERT_TRUE(StartHub(port_, &error_text, kRotatedTokenA)) << error_text;
  const std::string rotated_cookie = LoginCookie();
  ASSERT_FALSE(rotated_cookie.empty());
  WsClient rotated_worker;
  ASSERT_TRUE(ConnectWorker(&rotated_worker, kRotatedTokenA));
  ASSERT_TRUE(rotated_worker.Send(MakeHello("machine-a")));
  ASSERT_TRUE(rotated_worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "welcome");
  ASSERT_TRUE(GetApi(rotated_cookie, "/api/machines", &response));
  const boost::json::array rotated_machines = ParseArray(response.body);
  ASSERT_EQ(rotated_machines.size(), 1u);
  EXPECT_FALSE(BoolField(rotated_machines[0].as_object(), "revoked"));
}

TEST_F(HubBlackBoxTest, SlowConsumerDisconnected) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient ui;
  ASSERT_TRUE(ui.Connect(port_, "/ws/ui",
                         {{"Cookie", "agent_hub_session=" + cookie}}, 4096));
  WsClient worker;
  ASSERT_TRUE(ConnectWorker(&worker, kWorkerTokenA));
  ASSERT_TRUE(worker.Send(MakeHello("machine-a")));
  std::string frame;
  ASSERT_TRUE(worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "welcome");
  ASSERT_TRUE(ui.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "machine");

  constexpr std::size_t kEventsPerBatch = 256;
  constexpr int kBatches = 4;
  constexpr std::size_t kPayloadBytes = 4096;
  std::int64_t first_seq = 1;
  for (int batch = 0; batch < kBatches; ++batch) {
    ASSERT_TRUE(worker.Send(MakeLargeEvents("slow", first_seq,
                                            kEventsPerBatch, kPayloadBytes)));
    first_seq += static_cast<std::int64_t>(kEventsPerBatch);
    ASSERT_TRUE(worker.Recv(&frame));
    EXPECT_EQ(StringField(ParseObject(frame), "type"), "cursor_ack");
  }
  // Let the UI sender hit the blocked socket and overflow its bounded queue.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  std::string ignored;
  agent_hub::tests::WsRecvStatus status =
      agent_hub::tests::WsRecvStatus::kFrame;
  for (;;) {
    status = ui.RecvFrame(&ignored);
    if (status != agent_hub::tests::WsRecvStatus::kFrame) {
      break;
    }
  }
  EXPECT_EQ(status, agent_hub::tests::WsRecvStatus::kClosed);
}

TEST_F(HubBlackBoxTest, WorkerOnceRegistersAndAuthenticates) {
  ASSERT_TRUE(StartWorker("once"));
  int exit_code = -1;
  ASSERT_TRUE(worker_process_.WaitForExit(std::chrono::seconds(10), &exit_code))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(exit_code, 0);

  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  boost::json::object machine;
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(5), &machine));
  EXPECT_EQ(StringField(machine, "machine_id"), "machine-a");
  EXPECT_FALSE(StringField(machine, "display_name").empty());
  EXPECT_FALSE(StringField(machine, "os").empty());
  EXPECT_FALSE(StringField(machine, "arch").empty());
  EXPECT_EQ(StringField(machine, "worker_version"),
            agent_hub::common::kVersion);
  const boost::json::value* capabilities = machine.if_contains("capabilities");
  ASSERT_NE(capabilities, nullptr);
  ASSERT_TRUE(capabilities->is_array());
  ASSERT_EQ(capabilities->get_array().size(), 2u);
  EXPECT_EQ(std::string(capabilities->get_array()[0].as_string()), "os:test");
  EXPECT_EQ(std::string(capabilities->get_array()[1].as_string()),
            "shell:bash");

  // A wrong bearer token fails the one-shot registration.
  ASSERT_TRUE(StartWorker("once", {}, "wrong-worker-token"));
  exit_code = -1;
  ASSERT_TRUE(worker_process_.WaitForExit(std::chrono::seconds(10), &exit_code))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(exit_code, 1);
}

TEST_F(HubBlackBoxTest, WorkerStopsGracefullyOnSignal) {
#ifdef _WIN32
  GTEST_SKIP() << "POSIX signal shutdown is covered on Linux/macOS";
#else
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(worker_process_.Stop(true), 0);
#endif
}

TEST_F(HubBlackBoxTest, WorkerRunSendsHeartbeatsAndEvents) {
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  boost::json::object machine;
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), &machine))
      << ReadFileOrEmpty(worker_log_path_);
  const std::int64_t first_seen = IntField(machine, "last_seen_ms");
  ASSERT_GT(first_seen, 0);
  const auto heartbeat_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  std::int64_t second_seen = first_seen;
  while (second_seen <= first_seen &&
         std::chrono::steady_clock::now() < heartbeat_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    boost::json::value machines_value;
    if (!GetApiJson(cookie, "/api/machines", &machines_value) ||
        !machines_value.is_array()) {
      continue;
    }
    for (const boost::json::value& item : machines_value.get_array()) {
      if (!item.is_object()) {
        continue;
      }
      const boost::json::object& object = item.as_object();
      if (StringField(object, "machine_id") == "machine-a") {
        second_seen = IntField(object, "last_seen_ms");
        break;
      }
    }
  }
  EXPECT_GT(second_seen, first_seen);

  // The ingestion endpoint requires its bearer token for health and events.
  HttpResponse response;
  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "GET", "/healthz", "", {},
                          &response));
  EXPECT_EQ(response.status, 401u);
  boost::json::object event_body;
  event_body["session_id"] = "session-1";
  event_body["event_type"] = "tool_call";
  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "POST", "/events",
                          protocol::SerializeJson(event_body),
                          {{"Content-Type", "application/json"}},
                          &response));
  EXPECT_EQ(response.status, 401u);
  ASSERT_TRUE(HttpRequest(
      worker_ingest_port_, "POST", "/events", "not json",
      {{"Authorization", std::string("Bearer ") + kIngestToken},
       {"Content-Type", "application/json"}},
      &response));
  EXPECT_EQ(response.status, 400u);

  boost::json::object first_payload;
  first_payload["note"] = "alpha";
  ASSERT_TRUE(PostWorkerEvent("session-1", "tool_call",
                              boost::json::value(first_payload), &response));
  ASSERT_EQ(response.status, 200u);
  const boost::json::object first_ingest = ParseObject(response.body);
  EXPECT_TRUE(BoolField(first_ingest, "ok"));
  EXPECT_EQ(StringField(first_ingest, "session_id"), "session-1");
  EXPECT_EQ(IntField(first_ingest, "seq"), 1);

  boost::json::object second_payload;
  second_payload["note"] = "beta";
  ASSERT_TRUE(PostWorkerEvent("session-1", "tool_result",
                              boost::json::value(second_payload), &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(IntField(ParseObject(response.body), "seq"), 2);

  boost::json::array events;
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "session-1", 2,
                            std::chrono::seconds(10), &events))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_EQ(events.size(), 2u);
  for (const boost::json::value& item : events) {
    ASSERT_TRUE(item.is_object());
    const boost::json::object& object = item.as_object();
    const std::int64_t seq = IntField(object, "seq");
    EXPECT_GT(IntField(object, "received_at_ms"), 0);
    const boost::json::value* payload = object.if_contains("payload");
    ASSERT_NE(payload, nullptr);
    ASSERT_TRUE(payload->is_object());
    if (seq == 1) {
      EXPECT_EQ(StringField(object, "event_type"), "tool_call");
      EXPECT_EQ(StringField(payload->as_object(), "note"), "alpha");
    } else if (seq == 2) {
      EXPECT_EQ(StringField(object, "event_type"), "tool_result");
      EXPECT_EQ(StringField(payload->as_object(), "note"), "beta");
    } else {
      ADD_FAILURE() << "unexpected seq: " << seq;
    }
  }
}

TEST_F(HubBlackBoxTest, ObservedLaunchSessionAdapterCapability) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));

  std::int64_t task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Observed launch task", "demo",
                         {"lease:holder"}, {"src/**"}, &task_id));
  WsClient holder;
  ASSERT_TRUE(ConnectWorker(&holder, kWorkerTokenA));
  ASSERT_TRUE(holder.Send(MakeHelloWithCapabilities(
      "machine-a", {"lease:holder", "os:test", "shell:bash"})));
  std::string frame;
  ASSERT_TRUE(holder.Recv(&frame));
  ASSERT_EQ(StringField(ParseObject(frame), "type"), "welcome");
  boost::json::object claim_response;
  ASSERT_TRUE(RequestJson(&holder,
                          ClaimTaskFrame(task_id, "launch-observe"),
                          &claim_response));
  ASSERT_EQ(StringField(claim_response, "type"), "task_claimed");

  HttpResponse response;
  boost::json::object start_payload;
  start_payload["runtime"] = "cli";
  start_payload["label"] = "launch run";
  ASSERT_TRUE(PostWorkerEvent("launch-observe", "session_start",
                              boost::json::value(start_payload), &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object session;
  ASSERT_TRUE(WaitForSessionState(cookie, "machine-a", "launch-observe",
                                  "active", std::chrono::seconds(5),
                                  &session));
  EXPECT_EQ(StringField(session, "adapter"), "cli-launch");
  const boost::json::object capabilities =
      ObjectField(session, "capabilities");
  EXPECT_TRUE(BoolField(capabilities, "view_events"));
  EXPECT_FALSE(BoolField(capabilities, "inbox_messages"));
  EXPECT_FALSE(BoolField(capabilities, "can_prompt"));
  EXPECT_FALSE(BoolField(capabilities, "streaming_items"));
  EXPECT_FALSE(BoolField(capabilities, "workspace_files"));

  boost::json::value detail_value;
  ASSERT_TRUE(GetApiJson(cookie,
                         "/api/tasks/" + std::to_string(task_id),
                         &detail_value) &&
              detail_value.is_object());
  const boost::json::object& detail = detail_value.as_object();
  EXPECT_EQ(StringField(detail, "execution_mode"), "launch");
  const boost::json::object task_capabilities =
      ObjectField(detail, "capabilities");
  EXPECT_TRUE(BoolField(task_capabilities, "can_cancel"));
  EXPECT_FALSE(BoolField(task_capabilities, "can_prompt"));
  EXPECT_FALSE(BoolField(task_capabilities, "workspace_files"));
  EXPECT_FALSE(BoolField(task_capabilities, "inbox_messages"));
}

TEST_F(HubBlackBoxTest, WorkerIngestSessionMetadataUpdatesRuntimeAndLabel) {
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());

  HttpResponse response;
  boost::json::object start_payload;
  start_payload["runtime"] = "pi";
  start_payload["label"] = "initial";
  ASSERT_TRUE(PostWorkerEvent("pi-session", "session_start",
                              boost::json::value(start_payload), &response));
  ASSERT_EQ(response.status, 200u);
  boost::json::object rename_payload;
  rename_payload["runtime"] = "pi";
  rename_payload["label"] = "renamed";
  ASSERT_TRUE(PostWorkerEvent("pi-session", "session_info_changed",
                              boost::json::value(rename_payload), &response));
  ASSERT_EQ(response.status, 200u);
  boost::json::array events;
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "pi-session", 2,
                            std::chrono::seconds(10), &events))
      << ReadFileOrEmpty(worker_log_path_);

  const auto find_session =
      [](const boost::json::array& sessions, const std::string& machine_id,
         const std::string& session_id) -> const boost::json::object* {
    for (const boost::json::value& item : sessions) {
      if (!item.is_object()) {
        continue;
      }
      const boost::json::object& session = item.as_object();
      if (StringFieldOrEmpty(session, "machine_id") == machine_id &&
          StringFieldOrEmpty(session, "session_id") == session_id) {
        return &session;
      }
    }
    return nullptr;
  };

  ASSERT_TRUE(GetApi(cookie, "/api/sessions", &response));
  ASSERT_EQ(response.status, 200u);
  boost::json::array sessions = ParseArray(response.body);
  const boost::json::object* session =
      find_session(sessions, "machine-a", "pi-session");
  ASSERT_NE(session, nullptr);
  EXPECT_EQ(StringFieldOrEmpty(*session, "runtime"), "pi");
  EXPECT_EQ(StringFieldOrEmpty(*session, "label"), "renamed");
  EXPECT_EQ(StringFieldOrEmpty(*session, "working_dir"), "");

  boost::json::object clear_payload;
  clear_payload["label"] = "";
  ASSERT_TRUE(PostWorkerEvent("pi-session", "session_info_changed",
                              boost::json::value(clear_payload), &response));
  ASSERT_EQ(response.status, 200u);
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "pi-session", 3,
                            std::chrono::seconds(10), &events))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(GetApi(cookie, "/api/sessions", &response));
  ASSERT_EQ(response.status, 200u);
  sessions = ParseArray(response.body);
  session = find_session(sessions, "machine-a", "pi-session");
  ASSERT_NE(session, nullptr);
  EXPECT_EQ(StringFieldOrEmpty(*session, "runtime"), "pi");
  EXPECT_EQ(StringFieldOrEmpty(*session, "label"), "");
}

TEST_F(HubBlackBoxTest, WorkerSpoolsOfflineReplaysAndPersistsAcrossRestart) {
  // Stop the fixture hub so the worker starts against an unreachable hub.
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);

  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  HttpResponse response;
  boost::json::object first_payload;
  first_payload["note"] = "one";
  ASSERT_TRUE(PostWorkerEvent("session-offline", "tool_call",
                              boost::json::value(first_payload), &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(IntField(ParseObject(response.body), "seq"), 1);
  boost::json::object second_payload;
  second_payload["note"] = "two";
  ASSERT_TRUE(PostWorkerEvent("session-offline", "tool_result",
                              boost::json::value(second_payload), &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(IntField(ParseObject(response.body), "seq"), 2);

  // Hard-stop the worker while both events are still spooled, then restart it.
  worker_process_.Stop(false);
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  boost::json::object third_payload;
  third_payload["note"] = "three";
  ASSERT_TRUE(PostWorkerEvent("session-offline", "tool_call",
                              boost::json::value(third_payload), &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(IntField(ParseObject(response.body), "seq"), 3);

  // Starting the hub lets the worker replay all queued events without loss.
  std::string error_text;
  ASSERT_TRUE(StartHub(port_, &error_text)) << error_text;
  std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  boost::json::array events;
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "session-offline", 3,
                            std::chrono::seconds(10), &events))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_EQ(events.size(), 3u);
  std::vector<std::int64_t> seqs;
  for (const boost::json::value& item : events) {
    ASSERT_TRUE(item.is_object());
    const boost::json::object& object = item.as_object();
    seqs.push_back(IntField(object, "seq"));
    const boost::json::value* payload = object.if_contains("payload");
    ASSERT_NE(payload, nullptr);
    ASSERT_TRUE(payload->is_object());
    if (IntField(object, "seq") == 1) {
      EXPECT_EQ(StringField(payload->as_object(), "note"), "one");
    } else if (IntField(object, "seq") == 2) {
      EXPECT_EQ(StringField(payload->as_object(), "note"), "two");
    } else if (IntField(object, "seq") == 3) {
      EXPECT_EQ(StringField(payload->as_object(), "note"), "three");
    }
  }
  std::sort(seqs.begin(), seqs.end());
  EXPECT_EQ(seqs, (std::vector<std::int64_t>{1, 2, 3}));

  // A hub outage after acked events spools new events and replays them.
#ifndef _WIN32
  EXPECT_EQ(process_.Stop(true), 0);
#else
  process_.Stop(false);
#endif
  std::this_thread::sleep_for(std::chrono::milliseconds(250));
  boost::json::object fourth_payload;
  fourth_payload["note"] = "four";
  ASSERT_TRUE(PostWorkerEvent("session-offline", "tool_result",
                              boost::json::value(fourth_payload), &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(IntField(ParseObject(response.body), "seq"), 4);
  ASSERT_TRUE(StartHub(port_, &error_text)) << error_text;
  cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "session-offline", 4,
                            std::chrono::seconds(10), &events))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_EQ(events.size(), 4u);
  seqs.clear();
  for (const boost::json::value& item : events) {
    const boost::json::object& object = item.as_object();
    const std::int64_t seq = IntField(object, "seq");
    seqs.push_back(seq);
    if (seq == 4) {
      const boost::json::value* payload = object.if_contains("payload");
      ASSERT_NE(payload, nullptr);
      ASSERT_TRUE(payload->is_object());
      EXPECT_EQ(StringField(payload->as_object(), "note"), "four");
    }
  }
  std::sort(seqs.begin(), seqs.end());
  EXPECT_EQ(seqs, (std::vector<std::int64_t>{1, 2, 3, 4}));

  // Even after the spool drains, sequence numbers survive a worker restart.
  worker_process_.Stop(false);
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  boost::json::object fifth_payload;
  fifth_payload["note"] = "five";
  ASSERT_TRUE(PostWorkerEvent("session-offline", "tool_call",
                              boost::json::value(fifth_payload), &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(IntField(ParseObject(response.body), "seq"), 5);
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "session-offline", 5,
                            std::chrono::seconds(10), &events))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_EQ(events.size(), 5u);
}

TEST_F(HubBlackBoxTest, WorkerReplaysDuplicateEventsIdempotently) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient seed_worker;
  ASSERT_TRUE(ConnectWorker(&seed_worker, kWorkerTokenA));
  ASSERT_TRUE(seed_worker.Send(MakeHello("machine-a")));
  std::string frame;
  ASSERT_TRUE(seed_worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "welcome");
  ASSERT_TRUE(seed_worker.Send(
      MakeEvents("session-replay", {{1, "seed_event"}})));
  ASSERT_TRUE(seed_worker.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "cursor_ack");
  boost::json::array seed_events;
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "session-replay", 1,
                            std::chrono::seconds(5), &seed_events));
  seed_worker.Close();

  // Stop the hub, spool the same (session, seq=1) plus seq=2 offline, then
  // restart the hub so the worker replays a duplicate that must be deduped.
#ifndef _WIN32
  EXPECT_EQ(process_.Stop(true), 0);
#else
  process_.Stop(false);
#endif
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  HttpResponse response;
  boost::json::object first_payload;
  first_payload["note"] = "one";
  ASSERT_TRUE(PostWorkerEvent("session-replay", "worker_event_one",
                              boost::json::value(first_payload), &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(IntField(ParseObject(response.body), "seq"), 1);
  boost::json::object second_payload;
  second_payload["note"] = "two";
  ASSERT_TRUE(PostWorkerEvent("session-replay", "worker_event_two",
                              boost::json::value(second_payload), &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(IntField(ParseObject(response.body), "seq"), 2);

  std::string error_text;
  ASSERT_TRUE(StartHub(port_, &error_text)) << error_text;
  const std::string restarted_cookie = LoginCookie();
  ASSERT_FALSE(restarted_cookie.empty());
  boost::json::array events;
  ASSERT_TRUE(WaitForEvents(restarted_cookie, "machine-a", "session-replay",
                            2, std::chrono::seconds(10), &events))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_EQ(events.size(), 2u);
  std::vector<std::int64_t> seqs;
  for (const boost::json::value& item : events) {
    ASSERT_TRUE(item.is_object());
    const boost::json::object& object = item.as_object();
    const std::int64_t seq = IntField(object, "seq");
    seqs.push_back(seq);
    const boost::json::value* payload = object.if_contains("payload");
    ASSERT_NE(payload, nullptr);
    ASSERT_TRUE(payload->is_object());
    if (seq == 1) {
      EXPECT_EQ(StringField(object, "event_type"), "seed_event");
      EXPECT_EQ(StringField(payload->as_object(), "note"), "test");
    } else if (seq == 2) {
      EXPECT_EQ(StringField(object, "event_type"), "worker_event_two");
      EXPECT_EQ(StringField(payload->as_object(), "note"), "two");
    }
  }
  std::sort(seqs.begin(), seqs.end());
  EXPECT_EQ(seqs, (std::vector<std::int64_t>{1, 2}));
}

TEST_F(HubBlackBoxTest, WorkerTrimsPartialSpoolTail) {
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  boost::json::object first_payload;
  first_payload["note"] = "before-tail";
  HttpResponse response;
  ASSERT_TRUE(PostWorkerEvent("session-tail", "tool_call",
                              boost::json::value(first_payload), &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(IntField(ParseObject(response.body), "seq"), 1);
  boost::json::array events;
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "session-tail", 1,
                            std::chrono::seconds(10), &events))
      << ReadFileOrEmpty(worker_log_path_);

  // Simulate a crash mid-append by adding a partial record to the spool.
  worker_process_.Stop(false);
  {
    std::ofstream tail(spool_path_, std::ios::binary | std::ios::app);
    ASSERT_TRUE(static_cast<bool>(tail));
    tail.write("bad", 3);
    tail.flush();
    ASSERT_TRUE(static_cast<bool>(tail));
  }
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  boost::json::object second_payload;
  second_payload["note"] = "after-tail";
  ASSERT_TRUE(PostWorkerEvent("session-tail", "tool_result",
                              boost::json::value(second_payload), &response));
  ASSERT_EQ(response.status, 200u);
  EXPECT_EQ(IntField(ParseObject(response.body), "seq"), 2);
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "session-tail", 2,
                            std::chrono::seconds(10), &events))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_EQ(events.size(), 2u);
  std::vector<std::int64_t> seqs;
  for (const boost::json::value& item : events) {
    ASSERT_TRUE(item.is_object());
    seqs.push_back(IntField(item.as_object(), "seq"));
  }
  std::sort(seqs.begin(), seqs.end());
  EXPECT_EQ(seqs, (std::vector<std::int64_t>{1, 2}));
}

TEST_F(HubBlackBoxTest, WorkerRejectsNonLoopbackIngestBind) {
  ASSERT_TRUE(StartWorker("run", {"--ingest-bind", "0.0.0.0"}));
  int exit_code = -1;
  ASSERT_TRUE(worker_process_.WaitForExit(std::chrono::seconds(5), &exit_code))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(exit_code, 2);
}

TEST_F(HubBlackBoxTest, WorkerRejectsEmptyPiWebDir) {
  ASSERT_TRUE(StartWorker("run", {"--pi-web-dir="}));
  int exit_code = -1;
  ASSERT_TRUE(worker_process_.WaitForExit(std::chrono::seconds(5), &exit_code))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(exit_code, 2);
  EXPECT_NE(ReadFileOrEmpty(worker_log_path_).find("--pi-web-dir"),
            std::string::npos);
}

TEST_F(HubBlackBoxTest, WindowsServiceCliValidatesAndRequiresScm) {
#ifndef _WIN32
  GTEST_SKIP() << "native Windows SCM service is Windows-only";
#else
  {
    agent_hub::tests::ChildProcess help_process;
    const std::string help_log = temp_dir_ + "/service-help.log";
    ASSERT_TRUE(help_process.Start(
        {agent_hub::tests::g_worker_bin, "service", "--help"}, help_log));
    int exit_code = -1;
    ASSERT_TRUE(
        help_process.WaitForExit(std::chrono::seconds(5), &exit_code))
        << ReadFileOrEmpty(help_log);
    EXPECT_EQ(exit_code, 0);
    const std::string help = ReadFileOrEmpty(help_log);
    EXPECT_NE(help.find("Usage: agent_worker <run|once|service>"),
              std::string::npos)
        << help;
    EXPECT_NE(help.find("service <name> <dir>"), std::string::npos) << help;
  }
  {
    agent_hub::tests::ChildProcess invalid_process;
    const std::string invalid_log = temp_dir_ + "/service-invalid.log";
    ASSERT_TRUE(invalid_process.Start(
        {agent_hub::tests::g_worker_bin, "service", "AgentHubWorkerTest",
         "relative-work", "--hub-url", "ws://127.0.0.1:1/ws/worker"},
        invalid_log));
    int exit_code = -1;
    ASSERT_TRUE(
        invalid_process.WaitForExit(std::chrono::seconds(5), &exit_code))
        << ReadFileOrEmpty(invalid_log);
    EXPECT_EQ(exit_code, 2);
    EXPECT_NE(ReadFileOrEmpty(invalid_log).find("absolute path"),
              std::string::npos);
  }
  {
    const std::string service_work = temp_dir_ + "/service-work";
    std::error_code ec;
    std::filesystem::create_directories(service_work, ec);
    ASSERT_FALSE(ec) << ec.message();
    agent_hub::tests::ChildProcess direct_process;
    const std::string direct_log = temp_dir_ + "/service-direct.log";
    ASSERT_TRUE(direct_process.Start(
        {agent_hub::tests::g_worker_bin, "service", "AgentHubWorkerTest",
         service_work, "--hub-url", "ws://127.0.0.1:1/ws/worker",
         "--machine-id", "machine-a", "--token", "secret",
         "--ingest-token", "ingest-secret", "--spool",
         temp_dir_ + "/service.spool"},
        direct_log));
    int exit_code = -1;
    ASSERT_TRUE(
        direct_process.WaitForExit(std::chrono::seconds(10), &exit_code))
        << ReadFileOrEmpty(direct_log);
    EXPECT_EQ(exit_code, 1);
    const std::string service_err_log =
        ReadFileOrEmpty(service_work + "/logs/worker.err.log");
    EXPECT_NE(
        service_err_log.find(
            "not started by the Windows Service Control Manager"),
        std::string::npos)
        << service_err_log;
  }
#endif
}

TEST_F(HubBlackBoxTest, WorkerRejectsEventsBeyondSpoolCap) {
  ASSERT_TRUE(StartWorker("run", {"--spool-max-bytes", "512"}));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  boost::json::object payload;
  payload["note"] = std::string(1000, 'x');
  HttpResponse response;
  ASSERT_TRUE(PostWorkerEvent("session-cap", "tool_call",
                              boost::json::value(payload), &response));
  EXPECT_EQ(response.status, 507u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "spool_full");
}

TEST_F(HubBlackBoxTest, TaskValidationAndUiNotifications) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient ui;
  ASSERT_TRUE(ConnectUi(&ui, cookie));

  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie, "/api/tasks", "{", &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_json");

  auto base_task = []() {
    boost::json::object body;
    body["title"] = "Fix parser";
    body["goal"] = "Make tests pass";
    body["repo"] = "demo";
    body["base_ref"] = "main";
    body["required_capabilities"] = boost::json::array();
    boost::json::array scope;
    scope.push_back("src/**");
    body["path_scope"] = std::move(scope);
    return body;
  };

  boost::json::object body = base_task();
  body.erase("title");
  ASSERT_TRUE(PostApi(cookie, "/api/tasks", protocol::SerializeJson(body),
                      &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_request");

  body = base_task();
  body["path_scope"] = boost::json::array();
  ASSERT_TRUE(PostApi(cookie, "/api/tasks", protocol::SerializeJson(body),
                      &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_request");

  body = base_task();
  boost::json::array bad_capabilities;
  bad_capabilities.push_back(7);
  body["required_capabilities"] = std::move(bad_capabilities);
  ASSERT_TRUE(PostApi(cookie, "/api/tasks", protocol::SerializeJson(body),
                      &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_request");

  for (const char* invalid_glob :
       {"../secret", "/abs/path", "C:/repo/file", "src\\file",
        "src//file", "src/./file"}) {
    body = base_task();
    boost::json::array scope;
    scope.push_back(invalid_glob);
    body["path_scope"] = std::move(scope);
    ASSERT_TRUE(PostApi(cookie, "/api/tasks", protocol::SerializeJson(body),
                        &response))
        << invalid_glob;
    EXPECT_EQ(response.status, 400u) << invalid_glob;
    EXPECT_EQ(StringField(ParseObject(response.body), "error"),
              "invalid_path_glob")
        << invalid_glob;
  }

  body = base_task();
  boost::json::array capabilities;
  capabilities.push_back("os:linux");
  body["required_capabilities"] = std::move(capabilities);
  ASSERT_TRUE(PostApi(cookie, "/api/tasks", protocol::SerializeJson(body),
                      &response));
  ASSERT_EQ(response.status, 200u);
  const boost::json::object create_body = ParseObject(response.body);
  EXPECT_TRUE(BoolField(create_body, "ok"));
  const boost::json::object task = ObjectField(create_body, "task");
  const std::int64_t task_id = IntField(task, "id");
  EXPECT_GT(task_id, 0);
  EXPECT_EQ(StringField(task, "title"), "Fix parser");
  EXPECT_EQ(StringField(task, "repo"), "demo");
  EXPECT_EQ(StringField(task, "state"), "pending");
  EXPECT_EQ(StringField(task, "branch"), "");
  EXPECT_EQ(StringField(task, "owner_machine"), "");
  EXPECT_EQ(StringField(task, "owner_session"), "");
  const boost::json::value* caps = task.if_contains("required_capabilities");
  ASSERT_NE(caps, nullptr);
  ASSERT_TRUE(caps->is_array());
  EXPECT_EQ(caps->get_array().size(), 1u);

  boost::json::object notification;
  ASSERT_TRUE(RecvNotificationOfType(&ui, "task", &notification));
  EXPECT_EQ(IntField(notification, "task_id"), task_id);

  ASSERT_TRUE(GetApi(cookie, "/api/tasks", &response));
  ASSERT_EQ(response.status, 200u);
  const boost::json::array tasks = ParseArray(response.body);
  ASSERT_EQ(tasks.size(), 1u);
  EXPECT_EQ(IntField(tasks[0].as_object(), "id"), task_id);
  EXPECT_EQ(StringField(tasks[0].as_object(), "state"), "pending");

  ASSERT_TRUE(HubRequest(port_, "POST", "/api/tasks",
                         protocol::SerializeJson(body),
                         {{"Content-Type", "application/json"}}, &response));
  EXPECT_EQ(response.status, 401u);
}

TEST_F(HubBlackBoxTest, TaskClaimCapabilityGateContentionAndLeaseConflict) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  std::int64_t task_missing = 0;
  std::int64_t task_main = 0;
  std::int64_t task_race = 0;
  std::int64_t task_lease = 0;
  std::int64_t task_blocked = 0;
  ASSERT_TRUE(CreateTask(cookie, "Needs magic", "demo", {"tool:magic"},
                         {"src/**"}, &task_missing));
  ASSERT_TRUE(CreateTask(cookie, "Main task", "demo", {}, {"src/**"},
                         &task_main));
  ASSERT_TRUE(CreateTask(cookie, "Race task", "demo", {"os:linux"},
                         {"docs/**"}, &task_race));
  ASSERT_TRUE(CreateTask(cookie, "Lease owner", "demo", {}, {"src/app/**"},
                         &task_lease));
  ASSERT_TRUE(CreateTask(cookie, "Blocked task", "demo", {},
                         {"src/app/**"}, &task_blocked));

  WsClient raw;
  ASSERT_TRUE(ConnectWorker(&raw, kWorkerTokenA));
  boost::json::object response;
  ASSERT_TRUE(RequestJson(&raw, ClaimTaskFrame(task_main), &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "not_registered");
  raw.Close();

  WsClient worker_a;
  WsClient worker_b;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_a, kWorkerTokenA, "machine-a"));
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_b, kWorkerTokenB, "machine-b"));

  ASSERT_TRUE(RequestJson(&worker_a, ClaimTaskFrame(task_missing), &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "capability_missing");

  ASSERT_TRUE(RequestJson(
      &worker_a, ClaimTaskFrame(task_main, "session-a", "claim-1"),
      &response));
  EXPECT_EQ(StringField(response, "type"), "task_claimed");
  EXPECT_EQ(StringField(response, "correlation_id"), "claim-1");
  const boost::json::object claimed = ObjectField(response, "task");
  EXPECT_EQ(StringField(claimed, "state"), "claimed");
  EXPECT_EQ(StringField(claimed, "owner_machine"), "machine-a");
  EXPECT_EQ(StringField(claimed, "owner_session"), "session-a");
  EXPECT_EQ(StringField(claimed, "branch"),
            "agent/machine-a-" + std::to_string(task_main));

  ASSERT_TRUE(RequestJson(&worker_b, ClaimTaskFrame(task_main), &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "task_conflict");

  ASSERT_TRUE(RequestJson(&worker_b, UpdateTaskFrame(task_main, "running"),
                         &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "task_not_owned");

  boost::json::object response_a;
  boost::json::object response_b;
  bool race_a_sent = false;
  bool race_b_sent = false;
  std::thread thread_a([&]() {
    race_a_sent = RequestJson(
        &worker_a, ClaimTaskFrame(task_race, "race-a", "race-a"), &response_a);
  });
  std::thread thread_b([&]() {
    race_b_sent = RequestJson(
        &worker_b, ClaimTaskFrame(task_race, "race-b", "race-b"), &response_b);
  });
  thread_a.join();
  thread_b.join();
  ASSERT_TRUE(race_a_sent);
  ASSERT_TRUE(race_b_sent);
  const bool a_won = StringField(response_a, "type") == "task_claimed";
  const bool b_won = StringField(response_b, "type") == "task_claimed";
  EXPECT_NE(a_won, b_won);
  const boost::json::object& loser = a_won ? response_b : response_a;
  EXPECT_EQ(StringField(loser, "type"), "error");
  EXPECT_EQ(StringField(loser, "code"), "task_conflict");

  ASSERT_TRUE(ClaimAndStart(&worker_a, task_lease, "lease-owner"));
  const std::int64_t held_lease = AcquireLease(
      &worker_a, task_lease, "demo", "src/app/main.cc", 60000);
  ASSERT_GT(held_lease, 0);

  ASSERT_TRUE(RequestJson(&worker_a, ClaimTaskFrame(task_blocked), &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "lease_conflict");
  EXPECT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_blocked,
                               "pending", std::chrono::seconds(2)));

  ASSERT_TRUE(RequestJson(&worker_b, ClaimTaskFrame(task_blocked), &response));
  EXPECT_EQ(StringField(response, "type"), "task_claimed");
  EXPECT_EQ(StringField(ObjectField(response, "task"), "owner_machine"),
            "machine-b");

  ASSERT_TRUE(RequestJson(&worker_b, ClaimTaskFrame(999999), &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "task_not_found");
}

TEST_F(HubBlackBoxTest, TaskLifecycleAndCancellation) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  std::int64_t task_done = 0;
  std::int64_t task_cancel = 0;
  std::int64_t task_fail = 0;
  std::int64_t task_pending_cancel = 0;
  ASSERT_TRUE(CreateTask(cookie, "Finish task", "demo", {}, {"src/**"},
                         &task_done));
  ASSERT_TRUE(CreateTask(cookie, "Cancel task", "demo", {}, {"src/**"},
                         &task_cancel));
  ASSERT_TRUE(CreateTask(cookie, "Fail task", "demo", {}, {"src/**"},
                         &task_fail));
  ASSERT_TRUE(CreateTask(cookie, "Pending cancel", "demo", {},
                         {"src/**"}, &task_pending_cancel));
  WsClient worker_a;
  WsClient worker_b;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_a, kWorkerTokenA, "machine-a"));
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_b, kWorkerTokenB, "machine-b"));

  boost::json::object response;
  ASSERT_TRUE(RequestJson(
      &worker_a, ClaimTaskFrame(task_done, "s1", "claim-1"), &response));
  EXPECT_EQ(StringField(response, "type"), "task_claimed");
  ASSERT_TRUE(RequestJson(&worker_a,
                         UpdateTaskFrame(task_done, "running", "s1-run",
                                         "run-1"),
                         &response));
  EXPECT_EQ(StringField(response, "type"), "task_updated");
  EXPECT_EQ(StringField(response, "correlation_id"), "run-1");
  EXPECT_EQ(StringField(ObjectField(response, "task"), "state"), "running");
  EXPECT_EQ(StringField(ObjectField(response, "task"), "owner_session"),
            "s1-run");
  const std::int64_t done_lease =
      AcquireLease(&worker_a, task_done, "demo", "src/**", 60000);
  ASSERT_GT(done_lease, 0);

  ASSERT_TRUE(RequestJson(
      &worker_a, UpdateTaskFrame(task_done, "done", {}, "done-1"),
      &response));
  EXPECT_EQ(StringField(response, "type"), "task_updated");
  EXPECT_EQ(StringField(response, "correlation_id"), "done-1");
  EXPECT_EQ(StringField(ObjectField(response, "task"), "state"), "done");
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", done_lease,
                               "released", std::chrono::seconds(2)));
  ASSERT_TRUE(RequestJson(&worker_a, RenewLeaseFrame(done_lease, 60000),
                         &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "lease_not_held");
  ASSERT_TRUE(RequestJson(&worker_a, UpdateTaskFrame(task_done, "running"),
                         &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "invalid_state");

  ASSERT_TRUE(ClaimAndStart(&worker_a, task_fail, "sf"));
  const std::int64_t fail_lease =
      AcquireLease(&worker_a, task_fail, "demo", "src/**", 60000);
  ASSERT_GT(fail_lease, 0);
  ASSERT_TRUE(RequestJson(&worker_a,
                         UpdateTaskFrame(task_fail, "failed", {}, "fail-1"),
                         &response));
  EXPECT_EQ(StringField(response, "type"), "task_updated");
  EXPECT_EQ(StringField(ObjectField(response, "task"), "state"), "failed");
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", fail_lease,
                               "released", std::chrono::seconds(2)));

  HttpResponse pending_cancel_response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_pending_cancel) +
                          "/cancel",
                      "", &pending_cancel_response));
  ASSERT_EQ(pending_cancel_response.status, 200u);
  EXPECT_EQ(StringField(ObjectField(ParseObject(pending_cancel_response.body),
                                    "task"),
                        "state"),
            "cancelled");

  ASSERT_TRUE(ClaimAndStart(&worker_a, task_cancel, "s2"));
  const std::int64_t cancel_lease =
      AcquireLease(&worker_a, task_cancel, "demo", "src/**", 60000);
  ASSERT_GT(cancel_lease, 0);
  boost::json::object operation;
  operation["kind"] = "argv";
  boost::json::array argv;
  argv.push_back("rm");
  argv.push_back("-rf");
  argv.push_back("tmp");
  operation["argv"] = std::move(argv);
  ASSERT_TRUE(RequestJson(
      &worker_a, GateRequestFrame(task_cancel, "s2", operation,
                                  "destructive command", "gate-1"),
      &response));
  EXPECT_EQ(StringField(response, "type"), "gate_pending");
  EXPECT_EQ(StringField(response, "correlation_id"), "gate-1");
  const boost::json::object pending_gate = ObjectField(response, "gate");
  const std::int64_t gate_id = IntField(pending_gate, "id");
  EXPECT_EQ(StringField(pending_gate, "state"), "pending");
  EXPECT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_cancel,
                               "waiting_gate", std::chrono::seconds(2)));

  ASSERT_TRUE(RequestJson(&worker_a, UpdateTaskFrame(task_cancel, "done"),
                         &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "invalid_state");

  const std::string cancel_target =
      "/api/tasks/" + std::to_string(task_cancel) + "/cancel";
  HttpResponse http_response;
  ASSERT_TRUE(PostApi(cookie, cancel_target, "", &http_response));
  ASSERT_EQ(http_response.status, 200u);
  const boost::json::object cancel_body = ParseObject(http_response.body);
  EXPECT_TRUE(BoolField(cancel_body, "ok"));
  EXPECT_EQ(StringField(ObjectField(cancel_body, "task"), "state"),
            "cancelled");
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", cancel_lease,
                               "released", std::chrono::seconds(2)));
  boost::json::object gate_snapshot;
  ASSERT_TRUE(WaitForItemState(cookie, "/api/gates", "id", gate_id, "denied",
                               std::chrono::seconds(2), &gate_snapshot));
  EXPECT_EQ(StringField(gate_snapshot, "decided_by"), "task_cancelled");

  std::vector<boost::json::object> pushes;
  ASSERT_TRUE(RecvNotifications(&worker_a,
                                {"lease_revoked", "gate_decision"}, &pushes))
      << ReadFileOrEmpty(log_path_);
  bool saw_lease_push = false;
  bool saw_gate_push = false;
  for (const boost::json::object& push : pushes) {
    const std::string type = StringField(push, "type");
    if (type == "lease_revoked") {
      const boost::json::object lease = ObjectField(push, "lease");
      EXPECT_EQ(IntField(lease, "id"), cancel_lease);
      EXPECT_EQ(StringField(lease, "state"), "released");
      saw_lease_push = true;
    } else if (type == "gate_decision") {
      const boost::json::object gate = ObjectField(push, "gate");
      EXPECT_EQ(IntField(gate, "id"), gate_id);
      EXPECT_EQ(StringField(gate, "state"), "denied");
      EXPECT_EQ(StringField(gate, "decided_by"), "task_cancelled");
      saw_gate_push = true;
    }
  }
  EXPECT_TRUE(saw_lease_push);
  EXPECT_TRUE(saw_gate_push);

  ASSERT_TRUE(PostApi(cookie, cancel_target, "", &http_response));
  EXPECT_EQ(http_response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(http_response.body), "error"),
            "invalid_state");
  ASSERT_TRUE(PostApi(cookie, "/api/tasks/999999/cancel", "", &http_response));
  EXPECT_EQ(http_response.status, 404u);
  EXPECT_EQ(StringField(ParseObject(http_response.body), "error"),
            "not_found");
  ASSERT_TRUE(HubRequest(port_, "POST", cancel_target, "", {},
                         &http_response));
  EXPECT_EQ(http_response.status, 401u);

  ASSERT_TRUE(RequestJson(&worker_b, ClaimTaskFrame(task_cancel), &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "invalid_state");
}

TEST_F(HubBlackBoxTest, LeaseLifecycleOverlapRenewRevokeExpiryDisconnect) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  std::int64_t task_a = 0;
  std::int64_t task_b = 0;
  ASSERT_TRUE(CreateTask(cookie, "Lease A", "demo", {}, {"src/**", "docs/**"},
                         &task_a));
  ASSERT_TRUE(CreateTask(cookie, "Lease B", "demo", {}, {"src/**", "docs/**"},
                         &task_b));
  WsClient worker_a;
  WsClient worker_b;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_a, kWorkerTokenA, "machine-a"));
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_b, kWorkerTokenB, "machine-b"));
  ASSERT_TRUE(ClaimAndStart(&worker_a, task_a, "s1"));
  ASSERT_TRUE(ClaimAndStart(&worker_b, task_b, "s2"));

  boost::json::object response;
  ASSERT_TRUE(RequestJson(
      &worker_a, AcquireLeaseFrame(task_a, "demo", "../escape", 5000),
      &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "invalid_path_glob");
  ASSERT_TRUE(RequestJson(
      &worker_a, AcquireLeaseFrame(task_a, "other", "src/a", 5000),
      &response));
  EXPECT_EQ(StringField(response, "code"), "invalid_lease");
  ASSERT_TRUE(RequestJson(
      &worker_a, AcquireLeaseFrame(task_a, "demo", "src/a", 0),
      &response));
  EXPECT_EQ(StringField(response, "code"), "invalid_lease");
  ASSERT_TRUE(RequestJson(
      &worker_a,
      AcquireLeaseFrame(task_a, "demo", "src/a", 86400001), &response));
  EXPECT_EQ(StringField(response, "code"), "invalid_lease");
  ASSERT_TRUE(RequestJson(
      &worker_b, AcquireLeaseFrame(task_a, "demo", "docs/a", 5000),
      &response));
  EXPECT_EQ(StringField(response, "code"), "task_not_owned");

  ASSERT_TRUE(RequestJson(
      &worker_a,
      AcquireLeaseFrame(task_a, "demo", "src/app/**", 60000, "s1",
                        "lease-1"),
      &response));
  EXPECT_EQ(StringField(response, "type"), "lease_granted");
  EXPECT_EQ(StringField(response, "correlation_id"), "lease-1");
  const boost::json::object first_lease = ObjectField(response, "lease");
  const std::int64_t lease_a1 = IntField(first_lease, "id");
  EXPECT_EQ(StringField(first_lease, "state"), "active");
  EXPECT_EQ(StringField(first_lease, "holder_machine"), "machine-a");
  EXPECT_EQ(StringField(first_lease, "holder_session"), "s1");
  EXPECT_EQ(IntField(first_lease, "task_id"), task_a);
  const std::int64_t first_expires =
      IntField(first_lease, "expires_at_ms");
  EXPECT_GT(first_expires, IntField(first_lease, "granted_at_ms"));

  ASSERT_TRUE(RequestJson(
      &worker_a,
      AcquireLeaseFrame(task_a, "demo", "src/app/main.cc", 5000),
      &response));
  EXPECT_EQ(StringField(response, "code"), "lease_conflict");
  ASSERT_TRUE(RequestJson(
      &worker_b,
      AcquireLeaseFrame(task_b, "demo", "src/app/*.cc", 5000), &response));
  EXPECT_EQ(StringField(response, "code"), "lease_conflict");
  ASSERT_TRUE(RequestJson(
      &worker_b,
      AcquireLeaseFrame(task_b, "demo", "src/App/main.cc", 5000),
      &response));
  EXPECT_EQ(StringField(response, "code"), "lease_conflict");
  const std::int64_t lease_b1 =
      AcquireLease(&worker_b, task_b, "demo", "src/app2/**", 60000, "s2");
  ASSERT_GT(lease_b1, 0);
  const std::int64_t lease_a_docs =
      AcquireLease(&worker_a, task_a, "demo", "docs/main.md", 60000, "s1");
  ASSERT_GT(lease_a_docs, 0);
  ASSERT_TRUE(RequestJson(
      &worker_b,
      AcquireLeaseFrame(task_b, "demo", "docs/????.md", 5000),
      &response));
  EXPECT_EQ(StringField(response, "code"), "lease_conflict");
  ASSERT_TRUE(RequestJson(
      &worker_b,
      AcquireLeaseFrame(task_b, "demo", "docs/m?in.md", 5000),
      &response));
  EXPECT_EQ(StringField(response, "code"), "lease_conflict");
  ASSERT_TRUE(RequestJson(&worker_a, ReleaseLeaseFrame(lease_a_docs),
                         &response));
  EXPECT_EQ(StringField(response, "type"), "lease_released");
  const std::int64_t lease_a_docs_wildcard = AcquireLease(
      &worker_a, task_a, "demo", "docs/m?in.md", 60000, "s1");
  ASSERT_GT(lease_a_docs_wildcard, 0);
  std::int64_t task_scope_conflict = 0;
  ASSERT_TRUE(CreateTask(cookie, "Scope conflict", "demo", {},
                         {"docs/main.md"}, &task_scope_conflict));
  ASSERT_TRUE(
      RequestJson(&worker_a, ClaimTaskFrame(task_scope_conflict), &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "lease_conflict");
  ASSERT_TRUE(RequestJson(&worker_a,
                         ReleaseLeaseFrame(lease_a_docs_wildcard),
                         &response));
  EXPECT_EQ(StringField(response, "type"), "lease_released");

  ASSERT_TRUE(RequestJson(
      &worker_a, RenewLeaseFrame(lease_a1, 60000, "renew-1"), &response));
  EXPECT_EQ(StringField(response, "type"), "lease_renewed");
  EXPECT_EQ(StringField(response, "correlation_id"), "renew-1");
  const boost::json::object renewed = ObjectField(response, "lease");
  EXPECT_EQ(IntField(renewed, "id"), lease_a1);
  EXPECT_GE(IntField(renewed, "expires_at_ms"), first_expires);
  ASSERT_TRUE(RequestJson(&worker_b, RenewLeaseFrame(lease_a1, 60000),
                         &response));
  EXPECT_EQ(StringField(response, "code"), "lease_not_held");
  ASSERT_TRUE(RequestJson(&worker_a, RenewLeaseFrame(999999, 60000),
                         &response));
  EXPECT_EQ(StringField(response, "code"), "lease_not_found");
  ASSERT_TRUE(RequestJson(&worker_a, RenewLeaseFrame(lease_a1, 0),
                         &response));
  EXPECT_EQ(StringField(response, "code"), "invalid_lease");
  ASSERT_TRUE(RequestJson(&worker_a,
                         RenewLeaseFrame(lease_a1, 86400001), &response));
  EXPECT_EQ(StringField(response, "code"), "invalid_lease");

  ASSERT_TRUE(RequestJson(
      &worker_b, ReleaseLeaseFrame(lease_b1, "release-1"), &response));
  EXPECT_EQ(StringField(response, "type"), "lease_released");
  EXPECT_EQ(StringField(response, "correlation_id"), "release-1");
  EXPECT_EQ(StringField(ObjectField(response, "lease"), "state"),
            "released");
  ASSERT_TRUE(RequestJson(&worker_b, RenewLeaseFrame(lease_b1, 60000),
                         &response));
  EXPECT_EQ(StringField(response, "code"), "lease_not_held");
  ASSERT_TRUE(RequestJson(&worker_b, ReleaseLeaseFrame(lease_b1),
                         &response));
  EXPECT_EQ(StringField(response, "code"), "lease_not_held");

  const std::int64_t lease_a2 =
      AcquireLease(&worker_a, task_a, "demo", "src/lib/**", 60000, "s1");
  ASSERT_GT(lease_a2, 0);
  const std::string revoke_target =
      "/api/leases/" + std::to_string(lease_a2) + "/revoke";
  HttpResponse http_response;
  ASSERT_TRUE(PostApi(cookie, revoke_target, "", &http_response));
  ASSERT_EQ(http_response.status, 200u);
  const boost::json::object revoke_body = ParseObject(http_response.body);
  EXPECT_TRUE(BoolField(revoke_body, "revoked"));
  const boost::json::object revoked_lease =
      ObjectField(revoke_body, "lease");
  EXPECT_EQ(IntField(revoked_lease, "id"), lease_a2);
  EXPECT_EQ(StringField(revoked_lease, "state"), "revoked");
  std::vector<boost::json::object> pushes;
  ASSERT_TRUE(RecvNotifications(&worker_a, {"lease_revoked"}, &pushes));
  const boost::json::object pushed_revoke =
      ObjectField(pushes[0], "lease");
  EXPECT_EQ(IntField(pushed_revoke, "id"), lease_a2);
  EXPECT_EQ(StringField(pushed_revoke, "state"), "revoked");
  ASSERT_TRUE(PostApi(cookie, revoke_target, "", &http_response));
  EXPECT_EQ(http_response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(http_response.body), "error"),
            "invalid_state");
  ASSERT_TRUE(PostApi(cookie, "/api/leases/999999/revoke", "",
                      &http_response));
  EXPECT_EQ(http_response.status, 404u);
  ASSERT_TRUE(HubRequest(port_, "POST", revoke_target, "", {},
                         &http_response));
  EXPECT_EQ(http_response.status, 401u);

  const std::int64_t lease_a3 =
      AcquireLease(&worker_a, task_a, "demo", "src/tmp/**", 150, "s1");
  ASSERT_GT(lease_a3, 0);
  boost::json::object expired_lease;
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", lease_a3,
                               "expired", std::chrono::seconds(5),
                               &expired_lease));
  pushes.clear();
  ASSERT_TRUE(RecvNotifications(&worker_a, {"lease_revoked"}, &pushes));
  const boost::json::object pushed_expiry =
      ObjectField(pushes[0], "lease");
  EXPECT_EQ(IntField(pushed_expiry, "id"), lease_a3);
  EXPECT_EQ(StringField(pushed_expiry, "state"), "expired");

  const std::int64_t lease_b3 =
      AcquireLease(&worker_b, task_b, "demo", "src/tmp/file", 60000, "s2");
  ASSERT_GT(lease_b3, 0);
  ASSERT_TRUE(RequestJson(&worker_b, ReleaseLeaseFrame(lease_b3),
                         &response));
  EXPECT_EQ(StringField(response, "type"), "lease_released");

  const std::int64_t lease_a4 =
      AcquireLease(&worker_a, task_a, "demo", "src/disc/**", 60000, "s1");
  ASSERT_GT(lease_a4, 0);
  worker_a.Close();
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", lease_a4,
                               "released", std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", lease_a1,
                               "released", std::chrono::seconds(5)));
  const std::int64_t lease_b4 =
      AcquireLease(&worker_b, task_b, "demo", "src/app/**", 60000, "s2");
  ASSERT_GT(lease_b4, 0);
  worker_b.Close();
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", lease_b4,
                               "released", std::chrono::seconds(5)));
}

TEST_F(HubBlackBoxTest, WorkerReconnectKeepsLeasesUntilReplacementEnds) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  std::int64_t task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Reconnect lease", "demo", {},
                         {"src/**"}, &task_id));
  WsClient worker_a;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_a, kWorkerTokenA, "machine-a"));
  ASSERT_TRUE(ClaimAndStart(&worker_a, task_id, "s1"));
  const std::int64_t lease_id = AcquireLease(
      &worker_a, task_id, "demo", "src/reconnect/**", 60000, "s1");
  ASSERT_GT(lease_id, 0);

  WsClient replacement;
  ASSERT_TRUE(ConnectWorker(&replacement, kWorkerTokenA));
  ASSERT_TRUE(replacement.Send("{"));
  std::string frame;
  ASSERT_TRUE(replacement.Recv(&frame));
  const boost::json::object bad_frame = ParseObject(frame);
  EXPECT_EQ(StringField(bad_frame, "type"), "error");
  EXPECT_EQ(StringField(bad_frame, "code"), "bad_json");
  worker_a.Close();
  const auto observe_deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
  bool lease_active = true;
  while (std::chrono::steady_clock::now() < observe_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    boost::json::value leases;
    ASSERT_TRUE(GetApiJson(cookie, "/api/leases", &leases));
    for (const boost::json::value& item : leases.as_array()) {
      if (!item.is_object()) {
        continue;
      }
      const boost::json::object& lease = item.as_object();
      if (IntField(lease, "id") == lease_id &&
          StringField(lease, "state") != "active") {
        lease_active = false;
      }
    }
    if (!lease_active) {
      break;
    }
  }
  EXPECT_TRUE(lease_active);

  replacement.Close();
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", lease_id,
                               "released", std::chrono::seconds(5)));
}

TEST_F(HubBlackBoxTest, RevokeExpiredUnsweptLeaseMarksExpired) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  std::int64_t task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Expired revoke", "demo", {},
                         {"src/**"}, &task_id));
  WsClient worker_a;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_a, kWorkerTokenA, "machine-a"));
  ASSERT_TRUE(ClaimAndStart(&worker_a, task_id, "s1"));
  // Align just after a sweep so the short lease is still active when revoked.
  const std::int64_t align_lease = AcquireLease(
      &worker_a, task_id, "demo", "src/align/**", 1, "s1");
  ASSERT_GT(align_lease, 0);
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", align_lease,
                               "expired", std::chrono::seconds(5)));
  std::vector<boost::json::object> pushes;
  ASSERT_TRUE(RecvNotifications(&worker_a, {"lease_revoked"}, &pushes));
  const std::int64_t lease_id = AcquireLease(
      &worker_a, task_id, "demo", "src/revoke/**", 1, "s1");
  ASSERT_GT(lease_id, 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  HttpResponse response;
  const std::string target =
      "/api/leases/" + std::to_string(lease_id) + "/revoke";
  ASSERT_TRUE(PostApi(cookie, target, "", &response));
  ASSERT_EQ(response.status, 200u);
  const boost::json::object body = ParseObject(response.body);
  EXPECT_FALSE(BoolField(body, "revoked"));
  const boost::json::object lease = ObjectField(body, "lease");
  EXPECT_EQ(StringField(lease, "state"), "expired");
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", lease_id,
                               "expired", std::chrono::seconds(2)));
}

TEST_F(HubBlackBoxTest, GateLifecycleApproveDenyAndLeaseRelease) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  std::int64_t task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Risky task", "demo", {}, {"src/**"},
                         &task_id));
  WsClient worker_a;
  WsClient worker_b;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_a, kWorkerTokenA, "machine-a"));
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_b, kWorkerTokenB, "machine-b"));

  boost::json::object response;
  ASSERT_TRUE(RequestJson(
      &worker_a, ClaimTaskFrame(task_id, "s1", "claim-1"), &response));
  EXPECT_EQ(StringField(response, "type"), "task_claimed");
  boost::json::object push_op;
  push_op["kind"] = "argv";
  boost::json::array push_argv;
  push_argv.push_back("git");
  push_argv.push_back("push");
  push_argv.push_back("--force-with-lease");
  push_argv.push_back("origin");
  push_argv.push_back("main");
  push_op["argv"] = std::move(push_argv);
  ASSERT_TRUE(RequestJson(
      &worker_a,
      GateRequestFrame(task_id, "s1", push_op, "forced push", "gate-0"),
      &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "invalid_state");
  ASSERT_TRUE(RequestJson(
      &worker_b, GateRequestFrame(task_id, "s1", push_op, "forced push"),
      &response));
  EXPECT_EQ(StringField(response, "code"), "task_not_owned");

  ASSERT_TRUE(RequestJson(&worker_a, UpdateTaskFrame(task_id, "running", "s1"),
                         &response));
  EXPECT_EQ(StringField(response, "type"), "task_updated");
  const std::int64_t lease_id =
      AcquireLease(&worker_a, task_id, "demo", "src/**", 60000, "s1");
  ASSERT_GT(lease_id, 0);

  ASSERT_TRUE(RequestJson(
      &worker_a,
      GateRequestFrame(task_id, "s1", push_op, "forced push", "gate-1"),
      &response));
  EXPECT_EQ(StringField(response, "type"), "gate_pending");
  EXPECT_EQ(StringField(response, "correlation_id"), "gate-1");
  const boost::json::object first_gate = ObjectField(response, "gate");
  const std::int64_t gate_1 = IntField(first_gate, "id");
  EXPECT_EQ(StringField(first_gate, "state"), "pending");
  EXPECT_EQ(StringField(first_gate, "machine_id"), "machine-a");
  EXPECT_EQ(StringField(first_gate, "session_id"), "s1");
  EXPECT_EQ(StringField(first_gate, "risk_reason"), "forced push");
  EXPECT_EQ(StringField(first_gate, "decided_by"), "");
  const boost::json::value* decided_at =
      first_gate.if_contains("decided_at_ms");
  ASSERT_NE(decided_at, nullptr);
  EXPECT_TRUE(decided_at->is_null());
  const boost::json::object recorded_op = ObjectField(first_gate, "operation");
  EXPECT_EQ(StringField(recorded_op, "kind"), "argv");
  const boost::json::value* recorded_argv = recorded_op.if_contains("argv");
  ASSERT_NE(recorded_argv, nullptr);
  ASSERT_TRUE(recorded_argv->is_array());
  ASSERT_EQ(recorded_argv->get_array().size(), 5u);
  EXPECT_EQ(recorded_argv->get_array()[2].as_string(), "--force-with-lease");
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id,
                               "waiting_gate", std::chrono::seconds(2)));
  ASSERT_TRUE(RequestJson(&worker_a, UpdateTaskFrame(task_id, "done"),
                         &response));
  EXPECT_EQ(StringField(response, "code"), "invalid_state");

  const std::string approve_target =
      "/api/gates/" + std::to_string(gate_1) + "/approve";
  HttpResponse http_response;
  ASSERT_TRUE(PostApi(cookie, approve_target, "", &http_response));
  ASSERT_EQ(http_response.status, 200u);
  const boost::json::object approve_body = ParseObject(http_response.body);
  EXPECT_TRUE(BoolField(approve_body, "ok"));
  const boost::json::object approved_gate =
      ObjectField(approve_body, "gate");
  EXPECT_EQ(StringField(approved_gate, "state"), "approved");
  EXPECT_EQ(StringField(approved_gate, "decided_by"), "operator");
  EXPECT_GT(IntField(approved_gate, "decided_at_ms"), 0);
  EXPECT_EQ(StringField(ObjectField(approve_body, "task"), "state"),
            "running");
  std::vector<boost::json::object> pushes;
  ASSERT_TRUE(RecvNotifications(&worker_a, {"gate_decision"}, &pushes));
  const boost::json::object approved_push =
      ObjectField(pushes[0], "gate");
  EXPECT_EQ(IntField(approved_push, "id"), gate_1);
  EXPECT_EQ(StringField(approved_push, "state"), "approved");
  EXPECT_EQ(StringField(approved_push, "decided_by"), "operator");
  ASSERT_TRUE(PostApi(cookie, approve_target, "", &http_response));
  EXPECT_EQ(http_response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(http_response.body), "error"),
            "invalid_state");
  ASSERT_TRUE(PostApi(cookie, "/api/gates/999999/approve", "",
                      &http_response));
  EXPECT_EQ(http_response.status, 404u);
  ASSERT_TRUE(HubRequest(port_, "POST", approve_target, "", {},
                         &http_response));
  EXPECT_EQ(http_response.status, 401u);

  boost::json::object rm_op;
  rm_op["kind"] = "argv";
  boost::json::array rm_argv;
  rm_argv.push_back("rm");
  rm_argv.push_back("-rf");
  rm_argv.push_back(".");
  rm_op["argv"] = std::move(rm_argv);
  ASSERT_TRUE(RequestJson(
      &worker_a,
      GateRequestFrame(task_id, "s1", rm_op, "destructive rm", "gate-2"),
      &response));
  EXPECT_EQ(StringField(response, "type"), "gate_pending");
  const std::int64_t gate_2 = IntField(ObjectField(response, "gate"), "id");

  const std::string deny_target =
      "/api/gates/" + std::to_string(gate_2) + "/deny";
  ASSERT_TRUE(PostApi(cookie, deny_target, "", &http_response));
  ASSERT_EQ(http_response.status, 200u);
  const boost::json::object deny_body = ParseObject(http_response.body);
  EXPECT_EQ(StringField(ObjectField(deny_body, "gate"), "state"),
            "denied");
  EXPECT_EQ(StringField(ObjectField(deny_body, "task"), "state"), "failed");
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", lease_id,
                               "released", std::chrono::seconds(2)));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id,
                               "failed", std::chrono::seconds(2)));
  pushes.clear();
  ASSERT_TRUE(RecvNotifications(
      &worker_a, {"gate_decision", "lease_revoked"}, &pushes));
  bool saw_gate_push = false;
  bool saw_lease_push = false;
  for (const boost::json::object& push : pushes) {
    const std::string type = StringField(push, "type");
    if (type == "gate_decision") {
      const boost::json::object gate = ObjectField(push, "gate");
      EXPECT_EQ(IntField(gate, "id"), gate_2);
      EXPECT_EQ(StringField(gate, "state"), "denied");
      saw_gate_push = true;
    } else if (type == "lease_revoked") {
      const boost::json::object lease = ObjectField(push, "lease");
      EXPECT_EQ(IntField(lease, "id"), lease_id);
      EXPECT_EQ(StringField(lease, "state"), "released");
      saw_lease_push = true;
    }
  }
  EXPECT_TRUE(saw_gate_push);
  EXPECT_TRUE(saw_lease_push);
  ASSERT_TRUE(RequestJson(
      &worker_a, GateRequestFrame(task_id, "s1", rm_op, "destructive rm"),
      &response));
  EXPECT_EQ(StringField(response, "code"), "invalid_state");
  ASSERT_TRUE(RequestJson(&worker_a, UpdateTaskFrame(task_id, "running"),
                         &response));
  EXPECT_EQ(StringField(response, "code"), "invalid_state");
}

TEST_F(HubBlackBoxTest, GateExpiresAsDenied) {
  process_.Stop(false);
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error_text;
  ASSERT_TRUE(StartHub(port_, &error_text, kWorkerTokenA,
                       {"--gate-ttl-ms", "1000"}))
      << error_text;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  std::int64_t task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Expiring task", "demo", {}, {"src/**"},
                         &task_id));
  WsClient worker_a;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_a, kWorkerTokenA, "machine-a"));
  ASSERT_TRUE(ClaimAndStart(&worker_a, task_id, "s1"));
  const std::int64_t lease_id =
      AcquireLease(&worker_a, task_id, "demo", "src/**", 60000, "s1");
  ASSERT_GT(lease_id, 0);
  boost::json::object operation;
  operation["kind"] = "git";
  operation["action"] = "force-push";
  boost::json::object response;
  ASSERT_TRUE(RequestJson(
      &worker_a,
      GateRequestFrame(task_id, "s1", operation, "forced push", "gate-1"),
      &response));
  ASSERT_EQ(StringField(response, "type"), "gate_pending");
  const std::int64_t gate_id = IntField(ObjectField(response, "gate"), "id");
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id,
                               "waiting_gate", std::chrono::seconds(2)));

  boost::json::object expired_gate;
  ASSERT_TRUE(WaitForItemState(cookie, "/api/gates", "id", gate_id, "denied",
                               std::chrono::seconds(5), &expired_gate));
  EXPECT_EQ(StringField(expired_gate, "decided_by"), "expired");
  const boost::json::value* decided_at =
      expired_gate.if_contains("decided_at_ms");
  ASSERT_NE(decided_at, nullptr);
  EXPECT_TRUE(decided_at->is_int64());
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id,
                               "failed", std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", lease_id,
                               "released", std::chrono::seconds(5)));

  std::vector<boost::json::object> pushes;
  ASSERT_TRUE(RecvNotifications(
      &worker_a, {"gate_decision", "lease_revoked"}, &pushes));
  bool saw_gate_push = false;
  bool saw_lease_push = false;
  for (const boost::json::object& push : pushes) {
    const std::string type = StringField(push, "type");
    if (type == "gate_decision") {
      const boost::json::object gate = ObjectField(push, "gate");
      EXPECT_EQ(IntField(gate, "id"), gate_id);
      EXPECT_EQ(StringField(gate, "state"), "denied");
      EXPECT_EQ(StringField(gate, "decided_by"), "expired");
      saw_gate_push = true;
    } else if (type == "lease_revoked") {
      const boost::json::object lease = ObjectField(push, "lease");
      EXPECT_EQ(IntField(lease, "id"), lease_id);
      EXPECT_EQ(StringField(lease, "state"), "released");
      saw_lease_push = true;
    }
  }
  EXPECT_TRUE(saw_gate_push);
  EXPECT_TRUE(saw_lease_push);

  HttpResponse http_response;
  const std::string approve_target =
      "/api/gates/" + std::to_string(gate_id) + "/approve";
  ASSERT_TRUE(PostApi(cookie, approve_target, "", &http_response));
  EXPECT_EQ(http_response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(http_response.body), "error"),
            "invalid_state");
}

TEST_F(HubBlackBoxTest, LedgerMutationsNotifyUi) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient worker_a;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_a, kWorkerTokenA, "machine-a"));
  WsClient ui;
  ASSERT_TRUE(ConnectUi(&ui, cookie));

  std::int64_t task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Notify task", "demo", {}, {"src/**"},
                         &task_id));
  boost::json::object notification;
  ASSERT_TRUE(RecvNotificationOfType(&ui, "task", &notification));
  EXPECT_EQ(IntField(notification, "task_id"), task_id);

  boost::json::object response;
  ASSERT_TRUE(RequestJson(&worker_a, ClaimTaskFrame(task_id, "s1"),
                         &response));
  ASSERT_TRUE(RecvNotificationOfType(&ui, "task", &notification));
  EXPECT_EQ(IntField(notification, "task_id"), task_id);
  ASSERT_TRUE(RequestJson(&worker_a, UpdateTaskFrame(task_id, "running", "s1"),
                         &response));
  ASSERT_TRUE(RecvNotificationOfType(&ui, "task", &notification));
  EXPECT_EQ(IntField(notification, "task_id"), task_id);

  const std::int64_t lease_id =
      AcquireLease(&worker_a, task_id, "demo", "src/**", 60000, "s1");
  ASSERT_GT(lease_id, 0);
  ASSERT_TRUE(RecvNotificationOfType(&ui, "lease", &notification));
  EXPECT_EQ(IntField(notification, "lease_id"), lease_id);

  HttpResponse http_response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/leases/" + std::to_string(lease_id) + "/revoke",
                      "", &http_response));
  ASSERT_EQ(http_response.status, 200u);
  std::vector<boost::json::object> pushes;
  ASSERT_TRUE(RecvNotifications(&worker_a, {"lease_revoked"}, &pushes));
  ASSERT_TRUE(RecvNotificationOfType(&ui, "lease", &notification));
  EXPECT_EQ(IntField(notification, "lease_id"), lease_id);

  boost::json::object operation;
  operation["kind"] = "argv";
  boost::json::array argv;
  argv.push_back("git");
  argv.push_back("push");
  argv.push_back("--force");
  operation["argv"] = std::move(argv);
  ASSERT_TRUE(RequestJson(
      &worker_a,
      GateRequestFrame(task_id, "s1", operation, "forced push"), &response));
  ASSERT_EQ(StringField(response, "type"), "gate_pending");
  const std::int64_t gate_id = IntField(ObjectField(response, "gate"), "id");
  ASSERT_TRUE(RecvNotificationOfType(&ui, "gate", &notification));
  EXPECT_EQ(IntField(notification, "gate_id"), gate_id);

  ASSERT_TRUE(PostApi(cookie,
                      "/api/gates/" + std::to_string(gate_id) + "/approve",
                      "", &http_response));
  ASSERT_EQ(http_response.status, 200u);
  pushes.clear();
  ASSERT_TRUE(RecvNotifications(&worker_a, {"gate_decision"}, &pushes));
  ASSERT_TRUE(RecvNotificationOfType(&ui, "gate", &notification));
  EXPECT_EQ(IntField(notification, "gate_id"), gate_id);
}

TEST_F(HubBlackBoxTest, AlertsHeartbeatAndSessionThresholdsAndRecovery) {
  process_.Stop(false);
  ResetHubStorage();
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--heartbeat-lost-ms", "1000",
                        "--session-stuck-ms", "250"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient ui;
  ASSERT_TRUE(ConnectUi(&ui, cookie));
  WsClient worker_a;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_a, kWorkerTokenA,
                                       "machine-a"));

  auto is_active_heartbeat = [](const boost::json::object& alert) {
    return HasStringField(alert, "type", "heartbeat_lost") &&
           HasStringField(alert, "state", "active") &&
           HasStringField(alert, "machine_id", "machine-a");
  };
  std::vector<boost::json::object> alerts;
  boost::json::object hb_alert;
  ASSERT_TRUE(WaitForAlert(cookie, is_active_heartbeat,
                           std::chrono::seconds(3), &hb_alert));
  const std::int64_t hb_id = IntField(hb_alert, "id");
  EXPECT_GT(hb_id, 0);
  EXPECT_EQ(StringField(hb_alert, "session_id"), "");
  EXPECT_EQ(IntField(hb_alert, "task_id"), 0);
  EXPECT_EQ(IntField(hb_alert, "trigger_count"), 1);
  EXPECT_GT(IntField(hb_alert, "first_triggered_at_ms"), 0);
  EXPECT_EQ(IntField(hb_alert, "last_triggered_at_ms"),
            IntField(hb_alert, "first_triggered_at_ms"));
  const boost::json::value* resolved = hb_alert.if_contains("resolved_at_ms");
  ASSERT_NE(resolved, nullptr);
  EXPECT_TRUE(resolved->is_null());
  EXPECT_FALSE(StringFieldOrEmpty(hb_alert, "message").empty());
  const boost::json::object hb_details = ObjectField(hb_alert, "details");
  EXPECT_GT(IntField(hb_details, "last_seen_ms"), 0);
  EXPECT_EQ(IntField(hb_details, "threshold_ms"), 1000);
  {
    boost::json::value machines;
    ASSERT_TRUE(GetApiJson(cookie, "/api/machines", &machines));
    ASSERT_TRUE(machines.is_array());
    const boost::json::object* machine = nullptr;
    for (const boost::json::value& item : machines.get_array()) {
      if (item.is_object() &&
          HasStringField(item.as_object(), "machine_id", "machine-a")) {
        machine = &item.as_object();
        break;
      }
    }
    ASSERT_NE(machine, nullptr);
    EXPECT_FALSE(BoolField(*machine, "online"));
  }

  boost::json::object alert_notification;
  ASSERT_TRUE(RecvNotificationOfType(&ui, "alert", &alert_notification));
  EXPECT_EQ(IntField(alert_notification, "alert_id"), hb_id);

  // Repeated sweeps do not duplicate an active alert.
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  ASSERT_TRUE(GetAlerts(cookie, &alerts));
  int hb_active_count = 0;
  for (const boost::json::object& alert : alerts) {
    if (is_active_heartbeat(alert)) {
      ++hb_active_count;
      EXPECT_EQ(IntField(alert, "id"), hb_id);
      EXPECT_EQ(IntField(alert, "trigger_count"), 1);
    }
  }
  EXPECT_EQ(hb_active_count, 1);

  HttpResponse list_response;
  ASSERT_TRUE(GetApi(cookie, "/api/alerts?limit=0", &list_response));
  EXPECT_EQ(list_response.status, 400u);
  ASSERT_TRUE(GetApi(cookie, "/api/alerts?limit=1", &list_response));
  EXPECT_EQ(list_response.status, 200u);
  EXPECT_EQ(ParseArray(list_response.body).size(), 1u);

  // A heartbeat resolves the alert; losing it again creates a fresh one.
  ASSERT_TRUE(worker_a.Send(R"({"type":"heartbeat"})"));
  boost::json::object hb_resolved;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [hb_id](const boost::json::object& alert) {
        return HasStringField(alert, "type", "heartbeat_lost") &&
               HasStringField(alert, "state", "resolved") &&
               IntField(alert, "id") == hb_id;
      },
      std::chrono::seconds(3), &hb_resolved));
  EXPECT_GT(IntField(hb_resolved, "resolved_at_ms"), 0);
  EXPECT_EQ(IntField(hb_resolved, "trigger_count"), 1);
  {
    boost::json::value machines;
    ASSERT_TRUE(GetApiJson(cookie, "/api/machines", &machines));
    ASSERT_TRUE(machines.is_array());
    const boost::json::object* machine = nullptr;
    for (const boost::json::value& item : machines.get_array()) {
      if (item.is_object() &&
          HasStringField(item.as_object(), "machine_id", "machine-a")) {
        machine = &item.as_object();
        break;
      }
    }
    ASSERT_NE(machine, nullptr);
    EXPECT_TRUE(BoolField(*machine, "online"));
  }

  boost::json::object hb_alert_again;
  ASSERT_TRUE(WaitForAlert(cookie, is_active_heartbeat,
                           std::chrono::seconds(3), &hb_alert_again));
  const std::int64_t hb_again_id = IntField(hb_alert_again, "id");
  EXPECT_NE(hb_again_id, hb_id);
  EXPECT_EQ(IntField(hb_alert_again, "trigger_count"), 1);
  ASSERT_TRUE(worker_a.Send(R"({"type":"heartbeat"})"));
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [hb_again_id](const boost::json::object& alert) {
        return HasStringField(alert, "type", "heartbeat_lost") &&
               HasStringField(alert, "state", "resolved") &&
               IntField(alert, "id") == hb_again_id;
      },
      std::chrono::seconds(3)));

  auto send_event = [&worker_a](std::int64_t seq,
                                const std::string& event_type,
                                const boost::json::object& payload) {
    boost::json::object ack;
    if (!RequestJson(
            &worker_a,
            MakeEventFrame("session-stuck", seq, event_type, payload),
            &ack)) {
      return false;
    }
    return StringField(ack, "type") == "cursor_ack";
  };
  boost::json::object first_payload;
  first_payload["note"] = "start";
  ASSERT_TRUE(send_event(1, "tool_call", first_payload));
  auto is_active_stuck = [](const boost::json::object& alert) {
    return HasStringField(alert, "type", "session_stuck") &&
           HasStringField(alert, "state", "active") &&
           HasStringField(alert, "machine_id", "machine-a") &&
           HasStringField(alert, "session_id", "session-stuck");
  };
  boost::json::object stuck_alert;
  ASSERT_TRUE(WaitForAlert(cookie, is_active_stuck,
                           std::chrono::seconds(3), &stuck_alert));
  const std::int64_t stuck_id = IntField(stuck_alert, "id");
  EXPECT_EQ(IntField(stuck_alert, "task_id"), 0);
  EXPECT_EQ(StringField(stuck_alert, "branch"), "");
  EXPECT_EQ(IntField(stuck_alert, "trigger_count"), 1);
  EXPECT_FALSE(
      StringFieldOrEmpty(stuck_alert, "message").empty());
  const boost::json::object stuck_details =
      ObjectField(stuck_alert, "details");
  EXPECT_GT(IntField(stuck_details, "last_event_ms"), 0);
  EXPECT_EQ(IntField(stuck_details, "threshold_ms"), 250);
  const boost::json::value* stuck_resolved_field =
      stuck_alert.if_contains("resolved_at_ms");
  ASSERT_NE(stuck_resolved_field, nullptr);
  EXPECT_TRUE(stuck_resolved_field->is_null());

  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  ASSERT_TRUE(GetAlerts(cookie, &alerts));
  int stuck_active_count = 0;
  for (const boost::json::object& alert : alerts) {
    if (is_active_stuck(alert)) {
      ++stuck_active_count;
      EXPECT_EQ(IntField(alert, "id"), stuck_id);
      EXPECT_EQ(IntField(alert, "trigger_count"), 1);
    }
  }
  EXPECT_EQ(stuck_active_count, 1);

  // A new event resolves the stuck alert.
  ASSERT_TRUE(send_event(2, "tool_call", first_payload));
  boost::json::object stuck_resolved;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [stuck_id](const boost::json::object& alert) {
        return HasStringField(alert, "type", "session_stuck") &&
               HasStringField(alert, "state", "resolved") &&
               IntField(alert, "id") == stuck_id;
      },
      std::chrono::seconds(2), &stuck_resolved));
  EXPECT_GT(IntField(stuck_resolved, "resolved_at_ms"), 0);

  // Ending the session keeps it from re-triggering.
  boost::json::object shutdown_payload;
  shutdown_payload["reason"] = "done";
  ASSERT_TRUE(send_event(3, "session_shutdown", shutdown_payload));
  bool ended_found = false;
  const auto ended_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (!ended_found &&
         std::chrono::steady_clock::now() < ended_deadline) {
    boost::json::value sessions;
    if (GetApiJson(cookie, "/api/sessions", &sessions) &&
        sessions.is_array()) {
      for (const boost::json::value& item : sessions.get_array()) {
        if (!item.is_object()) {
          continue;
        }
        const boost::json::object& session = item.as_object();
        if (HasStringField(session, "session_id", "session-stuck") &&
            HasStringField(session, "state", "ended")) {
          ended_found = true;
          break;
        }
      }
    }
    if (!ended_found) {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
  }
  EXPECT_TRUE(ended_found);
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  ASSERT_TRUE(GetAlerts(cookie, &alerts));
  for (const boost::json::object& alert : alerts) {
    EXPECT_FALSE(is_active_stuck(alert));
  }
}

TEST_F(HubBlackBoxTest, AlertsRespectMaxThresholdsAndTokenBudgetBoundary) {
  process_.Stop(false);
  ResetHubStorage();
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--session-stuck-ms", "86400000",
                        "--heartbeat-lost-ms", "86400000",
                        "--token-budget-tokens", "1000000000000"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient worker_a;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_a, kWorkerTokenA,
                                       "machine-a"));

  boost::json::object ack;
  boost::json::object event_payload;
  event_payload["note"] = "max thresholds";
  ASSERT_TRUE(RequestJson(
      &worker_a,
      MakeEventFrame("sess-max", 1, "tool_call", event_payload), &ack));
  EXPECT_EQ(StringField(ack, "type"), "cursor_ack");
  boost::json::object usage_payload;
  usage_payload["total_tokens"] = 1000000000000LL;
  ASSERT_TRUE(RequestJson(
      &worker_a, MakeEventFrame("sess-max", 2, "usage", usage_payload),
      &ack));
  EXPECT_EQ(StringField(ack, "type"), "cursor_ack");

  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  std::vector<boost::json::object> alerts;
  ASSERT_TRUE(GetAlerts(cookie, &alerts));
  EXPECT_TRUE(alerts.empty());

  boost::json::value machines;
  ASSERT_TRUE(GetApiJson(cookie, "/api/machines", &machines));
  ASSERT_TRUE(machines.is_array());
  bool machine_found = false;
  for (const boost::json::value& item : machines.get_array()) {
    if (item.is_object() &&
        HasStringField(item.as_object(), "machine_id", "machine-a")) {
      machine_found = true;
      EXPECT_TRUE(BoolField(item.as_object(), "online"));
    }
  }
  EXPECT_TRUE(machine_found);

  boost::json::value sessions;
  ASSERT_TRUE(GetApiJson(cookie, "/api/sessions", &sessions));
  ASSERT_TRUE(sessions.is_array());
  bool session_found = false;
  for (const boost::json::value& item : sessions.get_array()) {
    if (item.is_object() &&
        HasStringField(item.as_object(), "session_id", "sess-max")) {
      session_found = true;
      EXPECT_EQ(StringField(item.as_object(), "state"), "active");
    }
  }
  EXPECT_TRUE(session_found);
}

TEST_F(HubBlackBoxTest, AlertsLeaseConflictBranchDriftAndTokenBudget) {
  process_.Stop(false);
  ResetHubStorage();
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--token-budget-tokens", "100",
                        "--session-stuck-ms", "60000",
                        "--heartbeat-lost-ms", "60000"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient worker_a;
  WsClient worker_b;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_a, kWorkerTokenA,
                                       "machine-a"));
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_b, kWorkerTokenB,
                                       "machine-b"));
  std::int64_t task_a = 0;
  std::int64_t task_b = 0;
  ASSERT_TRUE(CreateTask(cookie, "Task A", "demo", {}, {"src/**"},
                         &task_a));
  ASSERT_TRUE(CreateTask(cookie, "Task B", "demo", {}, {"src/**"},
                         &task_b));
  ASSERT_TRUE(ClaimAndStart(&worker_a, task_a, "sA"));
  ASSERT_TRUE(ClaimAndStart(&worker_b, task_b, "sB"));
  const std::int64_t lease_a = AcquireLease(
      &worker_a, task_a, "demo", "src/app/**", 60000, "sA");
  ASSERT_GT(lease_a, 0);

  boost::json::object response;
  ASSERT_TRUE(RequestJson(
      &worker_b,
      AcquireLeaseFrame(task_b, "demo", "src/app/main.cc", 5000, "sB"),
      &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "lease_conflict");
  boost::json::object conflict_alert;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [task_b](const boost::json::object& alert) {
        return HasStringField(alert, "type", "lease_conflict") &&
               HasStringField(alert, "state", "active") &&
               HasStringField(alert, "machine_id", "machine-b") &&
               IntField(alert, "task_id") == task_b;
      },
      std::chrono::seconds(2), &conflict_alert));
  const std::int64_t conflict_id = IntField(conflict_alert, "id");
  EXPECT_EQ(StringField(conflict_alert, "session_id"), "sB");
  EXPECT_EQ(IntField(conflict_alert, "trigger_count"), 1);
  const boost::json::value* conflict_resolved =
      conflict_alert.if_contains("resolved_at_ms");
  ASSERT_NE(conflict_resolved, nullptr);
  EXPECT_TRUE(conflict_resolved->is_null());
  const boost::json::object conflict_details =
      ObjectField(conflict_alert, "details");
  EXPECT_EQ(StringField(conflict_details, "operation"), "lease_acquire");
  EXPECT_EQ(StringField(conflict_details, "repo"), "demo");
  EXPECT_EQ(StringField(conflict_details, "path_glob"),
            "src/app/main.cc");
  EXPECT_EQ(IntField(conflict_details, "requested_ttl_ms"), 5000);
  EXPECT_EQ(IntField(conflict_details, "conflicting_lease_id"), lease_a);
  EXPECT_EQ(StringField(conflict_details, "conflicting_path_glob"),
            "src/app/**");
  EXPECT_EQ(StringField(conflict_details, "conflicting_holder_machine"),
            "machine-a");
  EXPECT_EQ(StringField(conflict_details, "conflicting_holder_session"),
            "sA");
  EXPECT_EQ(IntField(conflict_details, "conflicting_task_id"), task_a);

  // Repeated conflicts update the same alert instead of duplicating it.
  ASSERT_TRUE(RequestJson(
      &worker_b,
      AcquireLeaseFrame(task_b, "demo", "src/app/other.cc", 5000, "sB"),
      &response));
  EXPECT_EQ(StringField(response, "code"), "lease_conflict");
  boost::json::object conflict_repeat;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [conflict_id](const boost::json::object& alert) {
        return HasStringField(alert, "type", "lease_conflict") &&
               HasStringField(alert, "state", "active") &&
               IntField(alert, "id") == conflict_id &&
               IntField(alert, "trigger_count") == 2;
      },
      std::chrono::seconds(2), &conflict_repeat));
  EXPECT_EQ(StringField(ObjectField(conflict_repeat, "details"),
                        "path_glob"),
            "src/app/other.cc");
  std::vector<boost::json::object> alerts;
  ASSERT_TRUE(GetAlerts(cookie, &alerts));
  int active_conflicts = 0;
  for (const boost::json::object& alert : alerts) {
    if (HasStringField(alert, "type", "lease_conflict") &&
        HasStringField(alert, "state", "active") &&
        HasStringField(alert, "machine_id", "machine-b")) {
      ++active_conflicts;
      EXPECT_EQ(IntField(alert, "id"), conflict_id);
    }
  }
  EXPECT_EQ(active_conflicts, 1);

  // Releasing the conflicting lease resolves the alert.
  ASSERT_TRUE(RequestJson(&worker_a, ReleaseLeaseFrame(lease_a), &response));
  EXPECT_EQ(StringField(response, "type"), "lease_released");
  boost::json::object conflict_resolved_alert;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [conflict_id](const boost::json::object& alert) {
        return HasStringField(alert, "type", "lease_conflict") &&
               HasStringField(alert, "state", "resolved") &&
               IntField(alert, "id") == conflict_id;
      },
      std::chrono::seconds(3), &conflict_resolved_alert));
  EXPECT_GT(IntField(conflict_resolved_alert, "resolved_at_ms"), 0);
  EXPECT_EQ(IntField(conflict_resolved_alert, "trigger_count"), 2);

  // A new overlapping conflict opens a fresh alert.
  const std::int64_t lease_a2 = AcquireLease(
      &worker_a, task_a, "demo", "src/app/**", 60000, "sA");
  ASSERT_GT(lease_a2, 0);
  ASSERT_TRUE(RequestJson(
      &worker_b,
      AcquireLeaseFrame(task_b, "demo", "src/app/main.cc", 5000, "sB"),
      &response));
  EXPECT_EQ(StringField(response, "code"), "lease_conflict");
  boost::json::object conflict_second;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [conflict_id](const boost::json::object& alert) {
        return HasStringField(alert, "type", "lease_conflict") &&
               HasStringField(alert, "state", "active") &&
               IntField(alert, "id") != conflict_id;
      },
      std::chrono::seconds(2), &conflict_second));
  EXPECT_EQ(IntField(conflict_second, "trigger_count"), 1);

  boost::json::value tasks_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/tasks", &tasks_value));
  ASSERT_TRUE(tasks_value.is_array());
  std::string expected_branch;
  for (const boost::json::value& item : tasks_value.get_array()) {
    if (item.is_object() &&
        IntField(item.as_object(), "id") == task_a) {
      expected_branch = StringField(item.as_object(), "branch");
      break;
    }
  }
  ASSERT_FALSE(expected_branch.empty());

  auto send_a_event = [&worker_a](std::int64_t seq,
                                  const std::string& event_type,
                                  const boost::json::object& payload) {
    boost::json::object ack;
    if (!RequestJson(
            &worker_a, MakeEventFrame("sA", seq, event_type, payload),
            &ack)) {
      return false;
    }
    return StringField(ack, "type") == "cursor_ack";
  };

  // Branch progress reporting a different branch raises branch drift.
  boost::json::object drift_payload;
  drift_payload["task_id"] = task_a;
  drift_payload["repo"] = "demo";
  drift_payload["branch"] = "feature/drift";
  drift_payload["head_commit"] = "deadbeef";
  drift_payload["previous_head"] = "cafebabe";
  drift_payload["phase"] = "observed";
  drift_payload["changed"] = true;
  ASSERT_TRUE(send_a_event(1, "branch_progress", drift_payload));
  boost::json::object drift_alert;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [task_a](const boost::json::object& alert) {
        return HasStringField(alert, "type", "branch_drift") &&
               HasStringField(alert, "state", "active") &&
               HasStringField(alert, "machine_id", "machine-a") &&
               HasStringField(alert, "session_id", "sA") &&
               IntField(alert, "task_id") == task_a;
      },
      std::chrono::seconds(2), &drift_alert));
  const std::int64_t drift_id = IntField(drift_alert, "id");
  EXPECT_EQ(StringField(drift_alert, "branch"), "feature/drift");
  EXPECT_EQ(IntField(drift_alert, "trigger_count"), 1);
  const boost::json::object drift_details =
      ObjectField(drift_alert, "details");
  EXPECT_EQ(StringField(drift_details, "source"), "branch_progress");
  EXPECT_EQ(StringField(drift_details, "expected_repo"), "demo");
  EXPECT_EQ(StringField(drift_details, "observed_repo"), "demo");
  EXPECT_EQ(StringField(drift_details, "expected_branch"), expected_branch);
  EXPECT_EQ(StringField(drift_details, "observed_branch"), "feature/drift");
  EXPECT_EQ(StringField(drift_details, "head_commit"), "deadbeef");
  EXPECT_EQ(StringField(drift_details, "previous_head"), "cafebabe");
  EXPECT_EQ(StringField(drift_details, "phase"), "observed");
  EXPECT_TRUE(BoolField(drift_details, "changed"));

  drift_payload["branch"] = "feature/other";
  ASSERT_TRUE(send_a_event(2, "branch_progress", drift_payload));
  boost::json::object drift_repeat;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [drift_id](const boost::json::object& alert) {
        return HasStringField(alert, "type", "branch_drift") &&
               HasStringField(alert, "state", "active") &&
               IntField(alert, "id") == drift_id &&
               IntField(alert, "trigger_count") == 2;
      },
      std::chrono::seconds(2), &drift_repeat));
  EXPECT_EQ(StringField(drift_repeat, "branch"), "feature/other");
  EXPECT_EQ(StringField(ObjectField(drift_repeat, "details"),
                        "observed_branch"),
            "feature/other");

  drift_payload["branch"] = expected_branch;
  ASSERT_TRUE(send_a_event(3, "branch_progress", drift_payload));
  boost::json::object drift_resolved;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [drift_id](const boost::json::object& alert) {
        return HasStringField(alert, "type", "branch_drift") &&
               HasStringField(alert, "state", "resolved") &&
               IntField(alert, "id") == drift_id;
      },
      std::chrono::seconds(2), &drift_resolved));
  EXPECT_GT(IntField(drift_resolved, "resolved_at_ms"), 0);
  EXPECT_EQ(IntField(drift_resolved, "trigger_count"), 2);

  // Cumulative usage at or below budget stays quiet; crossing triggers.
  boost::json::object usage_payload;
  usage_payload["input_tokens"] = 40;
  usage_payload["output_tokens"] = 15;
  usage_payload["cache_read_tokens"] = 5;
  ASSERT_TRUE(send_a_event(4, "usage", usage_payload));
  usage_payload = {};
  usage_payload["total_tokens"] = 40;
  ASSERT_TRUE(send_a_event(5, "usage", usage_payload));
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  ASSERT_TRUE(GetAlerts(cookie, &alerts));
  for (const boost::json::object& alert : alerts) {
    EXPECT_FALSE(HasStringField(alert, "type", "token_budget_exceeded") &&
                 HasStringField(alert, "session_id", "sA"));
  }

  usage_payload = {};
  usage_payload["reasoning_tokens"] = 1;
  ASSERT_TRUE(send_a_event(6, "usage", usage_payload));
  boost::json::object budget_alert;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [](const boost::json::object& alert) {
        return HasStringField(alert, "type", "token_budget_exceeded") &&
               HasStringField(alert, "state", "active") &&
               HasStringField(alert, "machine_id", "machine-a") &&
               HasStringField(alert, "session_id", "sA");
      },
      std::chrono::seconds(2), &budget_alert));
  const std::int64_t budget_id = IntField(budget_alert, "id");
  EXPECT_EQ(IntField(budget_alert, "task_id"), task_a);
  EXPECT_EQ(StringField(budget_alert, "branch"), expected_branch);
  EXPECT_EQ(IntField(budget_alert, "trigger_count"), 1);
  const boost::json::object budget_details =
      ObjectField(budget_alert, "details");
  EXPECT_EQ(IntField(budget_details, "token_budget_tokens"), 100);
  EXPECT_EQ(IntField(budget_details, "reported_tokens"), 101);
  EXPECT_EQ(IntField(budget_details, "event_tokens"), 1);
  EXPECT_EQ(IntField(budget_details, "event_seq"), 6);

  usage_payload["total_tokens"] = 10;
  ASSERT_TRUE(send_a_event(7, "usage", usage_payload));
  boost::json::object budget_repeat;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [budget_id](const boost::json::object& alert) {
        return HasStringField(alert, "type", "token_budget_exceeded") &&
               HasStringField(alert, "state", "active") &&
               IntField(alert, "id") == budget_id &&
               IntField(alert, "trigger_count") == 2;
      },
      std::chrono::seconds(2), &budget_repeat));
  const boost::json::object repeat_details =
      ObjectField(budget_repeat, "details");
  EXPECT_EQ(IntField(repeat_details, "reported_tokens"), 111);
  EXPECT_EQ(IntField(repeat_details, "event_tokens"), 10);
  EXPECT_EQ(IntField(repeat_details, "event_seq"), 7);

  // Active alerts sort ahead of resolved history.
  ASSERT_TRUE(GetAlerts(cookie, &alerts));
  bool seen_resolved = false;
  for (const boost::json::object& alert : alerts) {
    const std::string state = StringField(alert, "state");
    if (state == "resolved") {
      seen_resolved = true;
    } else {
      EXPECT_FALSE(seen_resolved);
    }
  }

  boost::json::object shutdown_payload;
  ASSERT_TRUE(send_a_event(8, "session_shutdown", shutdown_payload));
  boost::json::object budget_resolved;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [budget_id](const boost::json::object& alert) {
        return HasStringField(alert, "type", "token_budget_exceeded") &&
               HasStringField(alert, "state", "resolved") &&
               IntField(alert, "id") == budget_id;
      },
      std::chrono::seconds(3), &budget_resolved));
  EXPECT_GT(IntField(budget_resolved, "resolved_at_ms"), 0);
  EXPECT_EQ(IntField(budget_resolved, "trigger_count"), 2);

  boost::json::value sessions;
  ASSERT_TRUE(GetApiJson(cookie, "/api/sessions", &sessions));
  ASSERT_TRUE(sessions.is_array());
  bool sA_ended = false;
  for (const boost::json::value& item : sessions.get_array()) {
    if (item.is_object() &&
        HasStringField(item.as_object(), "session_id", "sA") &&
        HasStringField(item.as_object(), "state", "ended")) {
      sA_ended = true;
      break;
    }
  }
  EXPECT_TRUE(sA_ended);
}

TEST_F(HubBlackBoxTest, TlsWorkerConnectsAndVerifiesCaBundle) {
  TestTlsFiles tls;
  ASSERT_TRUE(WriteTestTlsFiles(temp_dir_, &tls));
  std::string error_text;
  ASSERT_TRUE(StartTlsHub(tls, tls.server_cert, "127.0.0.1", tls.ca_cert,
                          &error_text))
      << error_text;
  const std::string wss_url =
      "wss://127.0.0.1:" + std::to_string(port_) + "/ws/worker";
  ASSERT_TRUE(StartWorker(
      "once", {"--hub-url", wss_url, "--ca-bundle", tls.ca_cert}));
  int exit_code = -1;
  ASSERT_TRUE(worker_process_.WaitForExit(std::chrono::seconds(10), &exit_code))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(exit_code, 0);
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  boost::json::object machine;
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(5), &machine))
      << ReadFileOrEmpty(log_path_);
}

TEST_F(HubBlackBoxTest, WorkerRejectsUntrustedCaBundle) {
  TestTlsFiles tls;
  ASSERT_TRUE(WriteTestTlsFiles(temp_dir_, &tls));
  std::string error_text;
  ASSERT_TRUE(StartTlsHub(tls, tls.server_cert, "127.0.0.1", tls.ca_cert,
                          &error_text))
      << error_text;
  const std::string wss_url =
      "wss://127.0.0.1:" + std::to_string(port_) + "/ws/worker";
  ASSERT_TRUE(StartWorker(
      "once",
      {"--hub-url", wss_url, "--ca-bundle", tls.untrusted_ca_cert}));
  int exit_code = -1;
  ASSERT_TRUE(worker_process_.WaitForExit(std::chrono::seconds(10), &exit_code))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(exit_code, 1);
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  boost::json::value machines;
  ASSERT_TRUE(GetApiJson(cookie, "/api/machines", &machines));
  ASSERT_TRUE(machines.is_array());
  EXPECT_TRUE(machines.get_array().empty());
}

TEST_F(HubBlackBoxTest, WorkerVerifiesHubHostname) {
  TestTlsFiles tls;
  ASSERT_TRUE(WriteTestTlsFiles(temp_dir_, &tls));
  std::string error_text;
  ASSERT_TRUE(StartTlsHub(tls, tls.wrong_host_cert, "wrong.example", "",
                          &error_text))
      << error_text;
  const std::string wss_url =
      "wss://127.0.0.1:" + std::to_string(port_) + "/ws/worker";
  ASSERT_TRUE(StartWorker(
      "once", {"--hub-url", wss_url, "--ca-bundle", tls.ca_cert}));
  int exit_code = -1;
  ASSERT_TRUE(worker_process_.WaitForExit(std::chrono::seconds(10), &exit_code))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(exit_code, 1);
}

TEST_F(HubBlackBoxTest, WssUrlRequiresCaBundle) {
  const std::string wss_url =
      "wss://127.0.0.1:" + std::to_string(port_) + "/ws/worker";
  ASSERT_TRUE(StartWorker("once", {"--hub-url", wss_url}));
  int exit_code = -1;
  ASSERT_TRUE(worker_process_.WaitForExit(std::chrono::seconds(5), &exit_code))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(exit_code, 2);

  ASSERT_TRUE(StartWorker(
      "once", {"--ca-bundle", temp_dir_ + "/ca.pem"}));
  exit_code = -1;
  ASSERT_TRUE(worker_process_.WaitForExit(std::chrono::seconds(5), &exit_code))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(exit_code, 2);
}

TEST_F(HubBlackBoxTest, TlsBrowserWebSocketReceivesNotification) {
  TestTlsFiles tls;
  ASSERT_TRUE(WriteTestTlsFiles(temp_dir_, &tls));
  std::string error_text;
  ASSERT_TRUE(StartTlsHub(tls, tls.server_cert, "127.0.0.1", tls.ca_cert,
                          &error_text))
      << error_text;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  WsClient ui;
  ASSERT_TRUE(ui.ConnectTls(
      port_, "/ws/ui", {{"Cookie", "agent_hub_session=" + cookie}},
      tls.ca_cert, "127.0.0.1"));
  const std::string wss_url =
      "wss://127.0.0.1:" + std::to_string(port_) + "/ws/worker";
  ASSERT_TRUE(StartWorker(
      "once", {"--hub-url", wss_url, "--ca-bundle", tls.ca_cert}));
  int exit_code = -1;
  ASSERT_TRUE(worker_process_.WaitForExit(std::chrono::seconds(10), &exit_code))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_EQ(exit_code, 0);
  std::string frame;
  ASSERT_TRUE(ui.Recv(&frame));
  const boost::json::object notification = ParseObject(frame);
  EXPECT_EQ(StringField(notification, "type"), "machine");
  EXPECT_EQ(StringField(notification, "machine_id"), "machine-a");
}

TEST_F(HubBlackBoxTest, ForgePullRequestLifecycleAndErrors) {
  HttpResponse response;
  const std::string disabled_cookie = LoginCookie();
  ASSERT_FALSE(disabled_cookie.empty());
  ASSERT_TRUE(PostApi(disabled_cookie, "/api/tasks/1/pull-request", "",
                      &response));
  EXPECT_EQ(response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "forge_not_configured");
  ASSERT_TRUE(PostApi(
      disabled_cookie, "/api/tasks/1/pull-request/refresh", "", &response));
  EXPECT_EQ(response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "forge_not_configured");

  MockForgeServer forge;
  ASSERT_TRUE(forge.Start());
  process_.Stop(false);
  ResetHubStorage();
  port_ = PickFreePort();
  ASSERT_NE(port_, 0);
  std::string error;
  ASSERT_TRUE(StartHub(
      port_, &error, kWorkerTokenA,
      {"--forge-url", "http://127.0.0.1:" + std::to_string(forge.port()),
       "--forge-token", "forge-secret-token", "--forge-repo",
       "demo=owner/demo"}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());

  WsClient worker;
  ASSERT_TRUE(
      ConnectAndRegisterWorker(&worker, kWorkerTokenA, "machine-a"));
  std::int64_t task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Forge task", "demo", {"os:linux"},
                         {"src/**"}, &task_id));
  ASSERT_TRUE(ClaimAndStart(&worker, task_id, "forge-session-1"));
  std::int64_t retry_task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Retry forge task", "demo",
                         {"os:linux"}, {"src/**"}, &retry_task_id));
  ASSERT_TRUE(
      ClaimAndStart(&worker, retry_task_id, "forge-session-2"));
  std::int64_t pending_task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Pending forge task", "demo",
                         {"os:linux"}, {"src/**"}, &pending_task_id));
  std::int64_t unmapped_task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Unmapped forge task", "other",
                         {"os:linux"}, {"src/**"}, &unmapped_task_id));

  boost::json::object task_json;
  ASSERT_TRUE(GetTaskJson(cookie, task_id, &task_json));
  const boost::json::value* initial_pr = task_json.if_contains("pull_request");
  ASSERT_NE(initial_pr, nullptr);
  EXPECT_TRUE(initial_pr->is_null());

  const std::string expected_branch =
      "agent/machine-a-" + std::to_string(task_id);
  const std::string expected_retry_branch =
      "agent/machine-a-" + std::to_string(retry_task_id);
  WsClient ui;
  ASSERT_TRUE(ConnectUi(&ui, cookie));

  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_id) +
                          "/pull-request",
                      "{\"title\":\"Forge PR\",\"body\":\"Custom body\"}",
                      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(response.body.find("forge-secret-token"), std::string::npos);
  {
    const boost::json::object body = ParseObject(response.body);
    EXPECT_TRUE(BoolField(body, "ok"));
    const boost::json::object pull = ObjectField(body, "pull_request");
    EXPECT_EQ(IntField(pull, "number"), 17);
    EXPECT_EQ(StringField(pull, "url"),
              "https://forge.example/owner/demo/pulls/17");
    EXPECT_EQ(StringField(pull, "state"), "open");
    EXPECT_EQ(StringField(pull, "title"), "Forge PR");
    EXPECT_EQ(StringField(pull, "head_branch"), expected_branch);
    EXPECT_EQ(StringField(pull, "base_branch"), "main");
    EXPECT_GT(IntField(pull, "created_at_ms"), 0);
    EXPECT_GT(IntField(pull, "updated_at_ms"), 0);
    const boost::json::value* merged = pull.if_contains("merged_at_ms");
    ASSERT_NE(merged, nullptr);
    EXPECT_TRUE(merged->is_null());
    const boost::json::object task_object = ObjectField(body, "task");
    const boost::json::object task_pull =
        ObjectField(task_object, "pull_request");
    EXPECT_EQ(IntField(task_pull, "number"), 17);
  }
  boost::json::object notification;
  ASSERT_TRUE(RecvNotificationOfType(&ui, "task", &notification));
  EXPECT_EQ(IntField(notification, "task_id"), task_id);

  const std::vector<MockForgeServer::RequestRecord> create_requests =
      forge.Requests();
  ASSERT_EQ(create_requests.size(), 1u);
  EXPECT_EQ(create_requests[0].method, "POST");
  EXPECT_EQ(create_requests[0].target,
            "/api/v1/repos/owner/demo/pulls");
  EXPECT_EQ(create_requests[0].authorization, "token forge-secret-token");
  {
    const boost::json::object create_body =
        ParseObject(create_requests[0].body);
    EXPECT_EQ(StringField(create_body, "title"), "Forge PR");
    EXPECT_EQ(StringField(create_body, "body"), "Custom body");
    EXPECT_EQ(StringField(create_body, "head"), expected_branch);
    EXPECT_EQ(StringField(create_body, "base"), "main");
  }
  EXPECT_EQ(ReadFileOrEmpty(log_path_).find("forge-secret-token"),
            std::string::npos);

  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_id) +
                          "/pull-request",
                      "", &response));
  EXPECT_EQ(response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "pull_request_exists");
  EXPECT_EQ(forge.Requests().size(), 1u);

  ASSERT_TRUE(GetTaskJson(cookie, task_id, &task_json));
  {
    const boost::json::object task_pull =
        ObjectField(task_json, "pull_request");
    EXPECT_EQ(StringField(task_pull, "state"), "open");
    EXPECT_EQ(IntField(task_pull, "number"), 17);
  }

  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_id) +
                          "/pull-request/refresh",
                      "", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  {
    const boost::json::object pull =
        ObjectField(ParseObject(response.body), "pull_request");
    EXPECT_EQ(StringField(pull, "state"), "open");
  }
  ASSERT_EQ(forge.Requests().size(), 2u);
  EXPECT_EQ(forge.Requests()[1].method, "GET");
  EXPECT_EQ(forge.Requests()[1].target,
            "/api/v1/repos/owner/demo/pulls/17");
  EXPECT_EQ(forge.Requests()[1].authorization, "token forge-secret-token");

  forge.SetPullState("closed", false);
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_id) +
                          "/pull-request/refresh",
                      "", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  {
    const boost::json::object pull =
        ObjectField(ParseObject(response.body), "pull_request");
    EXPECT_EQ(StringField(pull, "state"), "closed");
    const boost::json::value* merged = pull.if_contains("merged_at_ms");
    ASSERT_NE(merged, nullptr);
    EXPECT_TRUE(merged->is_null());
  }
  ASSERT_TRUE(RecvNotificationOfType(&ui, "task", &notification));
  EXPECT_EQ(IntField(notification, "task_id"), task_id);

  forge.SetPullState("merged", true);
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_id) +
                          "/pull-request/refresh",
                      "", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  std::int64_t merged_at_ms = 0;
  {
    const boost::json::object pull =
        ObjectField(ParseObject(response.body), "pull_request");
    EXPECT_EQ(StringField(pull, "state"), "merged");
    merged_at_ms = IntField(pull, "merged_at_ms");
    EXPECT_GT(merged_at_ms, 0);
  }
  ASSERT_TRUE(RecvNotificationOfType(&ui, "task", &notification));
  EXPECT_EQ(IntField(notification, "task_id"), task_id);
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_id) +
                          "/pull-request/refresh",
                      "", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  {
    const boost::json::object pull =
        ObjectField(ParseObject(response.body), "pull_request");
    EXPECT_EQ(IntField(pull, "merged_at_ms"), merged_at_ms);
  }

  forge.SetGetStatus(503);
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_id) +
                          "/pull-request/refresh",
                      "", &response));
  EXPECT_EQ(response.status, 502u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "forge_unavailable");
  forge.SetGetStatus(404);
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_id) +
                          "/pull-request/refresh",
                      "", &response));
  EXPECT_EQ(response.status, 404u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "not_found");
  forge.SetGetStatus(0);
  ASSERT_TRUE(GetTaskJson(cookie, task_id, &task_json));
  {
    const boost::json::object task_pull =
        ObjectField(task_json, "pull_request");
    EXPECT_EQ(StringField(task_pull, "state"), "merged");
    EXPECT_EQ(IntField(task_pull, "merged_at_ms"), merged_at_ms);
  }

  forge.SetCreateStatus(401);
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(retry_task_id) +
                          "/pull-request",
                      "", &response));
  EXPECT_EQ(response.status, 502u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "forge_unauthorized");
  forge.SetCreateStatus(422);
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(retry_task_id) +
                          "/pull-request",
                      "", &response));
  EXPECT_EQ(response.status, 409u);
  {
    const boost::json::object error_body = ParseObject(response.body);
    EXPECT_EQ(StringField(error_body, "error"), "forge_rejected");
    EXPECT_EQ(StringField(error_body, "message"), "scripted forge error");
  }
  ASSERT_TRUE(GetTaskJson(cookie, retry_task_id, &task_json));
  EXPECT_TRUE(task_json.if_contains("pull_request")->is_null());
  forge.SetCreateStatus(0);
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(retry_task_id) +
                          "/pull-request",
                      "{\"title\":\"Retry PR\"}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  {
    const boost::json::object pull =
        ObjectField(ParseObject(response.body), "pull_request");
    EXPECT_EQ(StringField(pull, "state"), "open");
    EXPECT_EQ(StringField(pull, "title"), "Retry PR");
    EXPECT_EQ(StringField(pull, "head_branch"), expected_retry_branch);
    EXPECT_EQ(StringField(pull, "base_branch"), "main");
    const std::string stored_body =
        StringField(ParseObject(forge.Requests().back().body), "body");
    EXPECT_NE(stored_body.find("Task #" + std::to_string(retry_task_id)),
              std::string::npos);
  }

  const std::string invalid_path =
      "/api/tasks/" + std::to_string(retry_task_id) + "/pull-request";
  ASSERT_TRUE(PostApi(cookie, invalid_path, "{bad json", &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_json");
  ASSERT_TRUE(
      PostApi(cookie, invalid_path, "{\"title\":123}", &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_request");
  ASSERT_TRUE(PostApi(cookie, invalid_path, "{\"title\":\"\"}", &response));
  EXPECT_EQ(response.status, 400u);
  ASSERT_TRUE(PostApi(cookie, invalid_path, "{\"body\":5}", &response));
  EXPECT_EQ(response.status, 400u);

  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(unmapped_task_id) +
                          "/pull-request",
                      "", &response));
  EXPECT_EQ(response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "forge_not_configured");
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(pending_task_id) +
                          "/pull-request",
                      "", &response));
  EXPECT_EQ(response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_state");
  ASSERT_TRUE(PostApi(cookie, "/api/tasks/999999/pull-request", "",
                      &response));
  EXPECT_EQ(response.status, 404u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "not_found");
  ASSERT_TRUE(PostApi(cookie, "/api/tasks/999999/pull-request/refresh", "",
                      &response));
  EXPECT_EQ(response.status, 404u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "not_found");
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(pending_task_id) +
                          "/pull-request/refresh",
                      "", &response));
  EXPECT_EQ(response.status, 404u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "not_found");

  for (const MockForgeServer::RequestRecord& request : forge.Requests()) {
    EXPECT_EQ(request.authorization, "token forge-secret-token");
    EXPECT_EQ(request.target.find("forge-secret-token"), std::string::npos);
    EXPECT_EQ(request.body.find("forge-secret-token"), std::string::npos);
  }
}

TEST(HubProcessTest, RejectsInvalidForgeConfiguration) {
  ASSERT_FALSE(agent_hub::tests::g_hub_bin.empty())
      << "pass --hub-bin=PATH (done by CTest)";
  const std::string temp_dir = CreateTempDir();
  ASSERT_FALSE(temp_dir.empty());
  struct Case {
    std::vector<std::string> extra;
    std::string expected;
  };
  const std::vector<Case> cases = {
      {{"--forge-url", "http://example.com:3000", "--forge-token",
        "secret", "--forge-repo", "demo=owner/demo"},
       "http is only allowed for loopback"},
      {{"--forge-url", "ftp://127.0.0.1:3000", "--forge-token", "secret",
        "--forge-repo", "demo=owner/demo"},
       "URL scheme must be http or https"},
      {{"--forge-url", "http://127.0.0.1:3000", "--forge-token", "secret"},
       "required together"},
      {{"--forge-url", "http://127.0.0.1:3000", "--forge-repo",
        "demo=owner/demo"},
       "required together"},
      {{"--forge-url", "http://127.0.0.1:3000", "--forge-token", "secret",
        "--forge-repo", "demo=owner"},
       "invalid --forge-repo owner/repo"},
      {{"--forge-url", "http://127.0.0.1:3000", "--forge-token", "secret",
        "--forge-repo", "demo=owner/demo", "--forge-repo",
        "demo=owner/other"},
       "duplicate forge repo name"},
      {{"--forge-url", "http://127.0.0.1:3000", "--forge-token",
        "has space", "--forge-repo", "demo=owner/demo"},
       "must not contain whitespace"},
      {{"--forge-url", "http://127.0.0.1:3000", "--forge-token", "secret",
        "--forge-repo", "missing-equals"},
       "--forge-repo expects NAME=OWNER/REPO"},
  };
  for (std::size_t i = 0; i < cases.size(); ++i) {
    const std::string log_path =
        temp_dir + "/forge-invalid-" + std::to_string(i) + ".log";
    std::vector<std::string> args = {
        agent_hub::tests::g_hub_bin,
        "--bind",
        "127.0.0.1",
        "--port",
        std::to_string(PickFreePort()),
        "--db",
        temp_dir + "/forge-invalid-" + std::to_string(i) + ".sqlite3",
        "--operator-token",
        kOperatorToken,
        "--worker-token",
        std::string("machine-a=") + kWorkerTokenA,
    };
    args.insert(args.end(), cases[i].extra.begin(), cases[i].extra.end());
    agent_hub::tests::ChildProcess process;
    ASSERT_TRUE(process.Start(args, log_path));
    int exit_code = -1;
    ASSERT_TRUE(process.WaitForExit(std::chrono::seconds(5), &exit_code))
        << ReadFileOrEmpty(log_path);
    EXPECT_EQ(exit_code, 2) << ReadFileOrEmpty(log_path);
    EXPECT_NE(ReadFileOrEmpty(log_path).find(cases[i].expected),
              std::string::npos)
        << ReadFileOrEmpty(log_path);
  }
  std::error_code ec;
  std::filesystem::remove_all(temp_dir, ec);
}

TEST(HubProcessTest, RequiresTlsCertAndKeyTogether) {
  ASSERT_FALSE(agent_hub::tests::g_hub_bin.empty())
      << "pass --hub-bin=PATH (done by CTest)";
  const std::string temp_dir = CreateTempDir();
  ASSERT_FALSE(temp_dir.empty());
  const std::string log_path = temp_dir + "/hub.log";
  agent_hub::tests::ChildProcess process;
  const std::vector<std::string> args = {
      agent_hub::tests::g_hub_bin,
      "--bind",
      "127.0.0.1",
      "--port",
      std::to_string(PickFreePort()),
      "--db",
      temp_dir + "/hub.sqlite3",
      "--operator-token",
      kOperatorToken,
      "--worker-token",
      std::string("machine-a=") + kWorkerTokenA,
      "--tls-cert",
      temp_dir + "/missing.pem",
  };
  ASSERT_TRUE(process.Start(args, log_path));
  int exit_code = -1;
  ASSERT_TRUE(process.WaitForExit(std::chrono::seconds(5), &exit_code))
      << ReadFileOrEmpty(log_path);
  EXPECT_EQ(exit_code, 2);
  std::error_code ec;
  std::filesystem::remove_all(temp_dir, ec);
}

TEST(HubProcessTest, RejectsTlsKeyMaterialFailure) {
  ASSERT_FALSE(agent_hub::tests::g_hub_bin.empty())
      << "pass --hub-bin=PATH (done by CTest)";
  const std::string temp_dir = CreateTempDir();
  ASSERT_FALSE(temp_dir.empty());
  const std::string log_path = temp_dir + "/hub.log";
  agent_hub::tests::ChildProcess process;
  const std::vector<std::string> args = {
      agent_hub::tests::g_hub_bin,
      "--bind",
      "127.0.0.1",
      "--port",
      std::to_string(PickFreePort()),
      "--db",
      temp_dir + "/hub.sqlite3",
      "--operator-token",
      kOperatorToken,
      "--worker-token",
      std::string("machine-a=") + kWorkerTokenA,
      "--tls-cert",
      temp_dir + "/missing-cert.pem",
      "--tls-key",
      temp_dir + "/missing-key.pem",
  };
  ASSERT_TRUE(process.Start(args, log_path));
  int exit_code = -1;
  ASSERT_TRUE(process.WaitForExit(std::chrono::seconds(5), &exit_code))
      << ReadFileOrEmpty(log_path);
  EXPECT_EQ(exit_code, 1);
  std::error_code ec;
  std::filesystem::remove_all(temp_dir, ec);
}

TEST(HubProcessTest, RejectsUnsafeBindAddress) {
  ASSERT_FALSE(agent_hub::tests::g_hub_bin.empty())
      << "pass --hub-bin=PATH (done by CTest)";
  const std::string temp_dir = CreateTempDir();
  ASSERT_FALSE(temp_dir.empty());
  const std::string log_path = temp_dir + "/hub.log";
  agent_hub::tests::ChildProcess process;
  const std::vector<std::string> args = {
      agent_hub::tests::g_hub_bin,
      "--bind",
      "0.0.0.0",
      "--port",
      std::to_string(PickFreePort()),
      "--db",
      temp_dir + "/hub.sqlite3",
      "--operator-token",
      kOperatorToken,
      "--worker-token",
      std::string("machine-a=") + kWorkerTokenA,
  };
  ASSERT_TRUE(process.Start(args, log_path));
  int exit_code = -1;
  ASSERT_TRUE(process.WaitForExit(std::chrono::seconds(5), &exit_code))
      << ReadFileOrEmpty(log_path);
  EXPECT_EQ(exit_code, 1);
  std::error_code ec;
  std::filesystem::remove_all(temp_dir, ec);
}

TEST(HubProcessTest, RejectsInvalidLimitsAndShowsHelp) {
  ASSERT_FALSE(agent_hub::tests::g_hub_bin.empty())
      << "pass --hub-bin=PATH (done by CTest)";
  const std::string temp_dir = CreateTempDir();
  ASSERT_FALSE(temp_dir.empty());

  const std::string help_log = temp_dir + "/help.log";
  {
    agent_hub::tests::ChildProcess process;
    ASSERT_TRUE(process.Start({agent_hub::tests::g_hub_bin, "--help"},
                              help_log));
    int exit_code = -1;
    ASSERT_TRUE(process.WaitForExit(std::chrono::seconds(5), &exit_code))
        << ReadFileOrEmpty(help_log);
    EXPECT_EQ(exit_code, 0);
    const std::string help = ReadFileOrEmpty(help_log);
    EXPECT_NE(help.find("--session-stuck-ms"), std::string::npos);
    EXPECT_NE(help.find("--heartbeat-lost-ms"), std::string::npos);
    EXPECT_NE(help.find("--token-budget-tokens"), std::string::npos);
    EXPECT_NE(help.find("--event-retention-ms"), std::string::npos);
    EXPECT_NE(help.find("--message-retention-ms"), std::string::npos);
    EXPECT_NE(help.find("--alert-retention-ms"), std::string::npos);
    EXPECT_NE(help.find("--session-item-retention-ms"), std::string::npos);
    EXPECT_NE(help.find("--forge-url"), std::string::npos);
    EXPECT_NE(help.find("--forge-token"), std::string::npos);
    EXPECT_NE(help.find("--forge-repo"), std::string::npos);
  }

  struct Case {
    const char* flag;
    const char* value;
  };
  const Case cases[] = {
      {"--session-stuck-ms", "0"},
      {"--session-stuck-ms", "86400001"},
      {"--session-stuck-ms", "abc"},
      {"--heartbeat-lost-ms", "0"},
      {"--heartbeat-lost-ms", "86400001"},
      {"--token-budget-tokens", "0"},
      {"--token-budget-tokens", "1000000000001"},
      {"--event-retention-ms", "-1"},
      {"--event-retention-ms", "31536000001"},
      {"--event-retention-ms", "abc"},
      {"--event-retention-ms", "1.5"},
      {"--message-retention-ms", "-1"},
      {"--message-retention-ms", "31536000001"},
      {"--message-retention-ms", "abc"},
      {"--message-retention-ms", "1.5"},
      {"--alert-retention-ms", "-1"},
      {"--alert-retention-ms", "31536000001"},
      {"--alert-retention-ms", "abc"},
      {"--alert-retention-ms", "1.5"},
      {"--session-item-retention-ms", "-1"},
      {"--session-item-retention-ms", "31536000001"},
      {"--session-item-retention-ms", "abc"},
      {"--session-item-retention-ms", "1.5"},
  };
  for (const Case& test_case : cases) {
    const std::string log_path = temp_dir + "/invalid.log";
    const std::vector<std::string> args = {
        agent_hub::tests::g_hub_bin,
        "--bind",
        "127.0.0.1",
        "--port",
        std::to_string(PickFreePort()),
        "--db",
        temp_dir + "/hub.sqlite3",
        "--operator-token",
        kOperatorToken,
        "--worker-token",
        std::string("machine-a=") + kWorkerTokenA,
        test_case.flag,
        test_case.value,
    };
    agent_hub::tests::ChildProcess process;
    ASSERT_TRUE(process.Start(args, log_path));
    int exit_code = -1;
    ASSERT_TRUE(process.WaitForExit(std::chrono::seconds(5), &exit_code))
        << ReadFileOrEmpty(log_path);
    EXPECT_EQ(exit_code, 2) << test_case.flag << "=" << test_case.value;
  }

  const char* valid_retention_values[] = {"0", "31536000000"};
  for (int i = 0; i < 2; ++i) {
    const std::string suffix = std::to_string(i);
    const std::uint16_t port = PickFreePort();
    ASSERT_NE(port, 0);
    const std::string log_path = temp_dir + "/live-" + suffix + ".log";
    agent_hub::tests::ChildProcess process;
    ASSERT_TRUE(process.Start(
        {agent_hub::tests::g_hub_bin, "--bind", "127.0.0.1", "--port",
         std::to_string(port), "--db", temp_dir + "/live-" + suffix +
             ".sqlite3",
         "--operator-token", kOperatorToken, "--worker-token",
         std::string("machine-a=") + kWorkerTokenA, "--event-retention-ms",
         valid_retention_values[i], "--message-retention-ms",
         valid_retention_values[i], "--alert-retention-ms",
         valid_retention_values[i], "--session-item-retention-ms",
         valid_retention_values[i]},
        log_path));
    const bool healthy = WaitForHealth(port, std::chrono::seconds(5));
    process.Stop(false);
    EXPECT_TRUE(healthy) << "--event-retention-ms="
                         << valid_retention_values[i] << "\n"
                         << ReadFileOrEmpty(log_path);
  }
  std::error_code ec;
  std::filesystem::remove_all(temp_dir, ec);
}

TEST_F(HubBlackBoxTest, WorkerExecutesTaskThroughLeaseWorktreeAndRuntime) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string worktree_root = temp_dir_ + "/worktrees";

  ASSERT_TRUE(StartWorker(
      "run", {"--runtime-command", agent_hub::tests::g_worker_bin,
              "--runtime-arg", "--help", "--worktree-root", worktree_root,
              "--repo", "demo=" + repo_path, "--git-command", git_path,
              "--task-poll-ms", "50", "--task-request-timeout-ms", "3000",
              "--lease-ttl-ms", "2000", "--task-timeout-ms", "8000"}))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  std::int64_t skipped_task = 0;
  ASSERT_TRUE(CreateTask(cookie, "Unconfigured repo", "other", {},
                         {"src/**"}, &skipped_task));
  std::int64_t task_id = 0;
  ASSERT_TRUE(
      CreateTask(cookie, "Worker task", "demo", {}, {"src/**"}, &task_id));
  boost::json::object task;
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id, "done",
                               std::chrono::seconds(15), &task))
      << ReadFileOrEmpty(worker_log_path_) << "\n"
      << ReadFileOrEmpty(log_path_);
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", skipped_task,
                               "pending", std::chrono::seconds(2)));
  const std::string expected_branch =
      "agent/machine-a-" + std::to_string(task_id);
  EXPECT_EQ(StringField(task, "branch"), expected_branch);

  const std::filesystem::path worktree_path =
      std::filesystem::path(worktree_root) / "demo" /
      ("machine-a-" + std::to_string(task_id));
  EXPECT_TRUE(std::filesystem::is_directory(worktree_path))
      << worktree_path.string();
  EXPECT_TRUE(std::filesystem::exists(worktree_path / ".git"));
  EXPECT_TRUE(std::filesystem::exists(worktree_path / "README.md"));
  const std::string branch_log = temp_dir_ + "/git_branch.log";
  ASSERT_TRUE(RunProcessArgs({git_path, "-C", worktree_path.string(),
                              "rev-parse", "--abbrev-ref", "HEAD"},
                             branch_log));
  EXPECT_EQ(TrimWhitespace(ReadFileOrEmpty(branch_log)), expected_branch);

  boost::json::object lease_event;
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [](const boost::json::object& event) {
        return HasStringField(event, "event_type", "lease_acquired");
      },
      std::chrono::seconds(5), &lease_event))
      << ReadFileOrEmpty(worker_log_path_);
  const boost::json::object* lease_payload = EventPayload(lease_event);
  ASSERT_NE(lease_payload, nullptr);
  EXPECT_EQ(StringField(*lease_payload, "path_glob"), "src/**");
  const std::int64_t lease_id = IntField(*lease_payload, "lease_id");
  ASSERT_GT(lease_id, 0);
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", lease_id,
                               "released", std::chrono::seconds(5)));

  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "runtime_output")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        return payload != nullptr &&
               HasStringField(*payload, "stream", "stdout") &&
               StringFieldOrEmpty(*payload, "text").find(
                   "Usage: agent_worker") != std::string::npos;
      },
      std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "task_completed")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return id != nullptr && id->is_int64() && id->get_int64() == task_id;
      },
      std::chrono::seconds(5)));
}

TEST_F(HubBlackBoxTest, WorkerGateApprovesOrDeniesRuntimeOperation) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string worktree_root = temp_dir_ + "/worktrees";

  ASSERT_TRUE(StartWorker(
      "run", {"--runtime-command", git_path, "--runtime-arg", "clean",
              "--runtime-arg", "-f", "--worktree-root", worktree_root,
              "--repo", "demo=" + repo_path, "--git-command", git_path,
              "--task-poll-ms", "50", "--task-request-timeout-ms", "3000",
              "--lease-ttl-ms", "3000", "--task-timeout-ms", "8000"}))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  std::int64_t approved_task = 0;
  ASSERT_TRUE(CreateTask(cookie, "Gate approve", "demo", {}, {"src/**"},
                         &approved_task));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", approved_task,
                               "waiting_gate", std::chrono::seconds(15)))
      << ReadFileOrEmpty(worker_log_path_);
  boost::json::object approve_gate;
  ASSERT_TRUE(WaitForGateForTask(cookie, approved_task, "pending",
                                 std::chrono::seconds(5), &approve_gate));
  const std::int64_t approve_gate_id = IntField(approve_gate, "id");
  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/gates/" + std::to_string(approve_gate_id) +
                          "/approve",
                      "", &response));
  ASSERT_EQ(response.status, 200u);
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", approved_task,
                               "done", std::chrono::seconds(15)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [approved_task](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "gate_decided")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return payload != nullptr && id != nullptr && id->is_int64() &&
               id->get_int64() == approved_task &&
               HasStringField(*payload, "state", "approved");
      },
      std::chrono::seconds(5)));

  std::int64_t denied_task = 0;
  ASSERT_TRUE(
      CreateTask(cookie, "Gate deny", "demo", {}, {"src/**"}, &denied_task));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", denied_task,
                               "waiting_gate", std::chrono::seconds(15)))
      << ReadFileOrEmpty(worker_log_path_);
  boost::json::object deny_gate;
  ASSERT_TRUE(WaitForGateForTask(cookie, denied_task, "pending",
                                 std::chrono::seconds(5), &deny_gate));
  const std::int64_t deny_gate_id = IntField(deny_gate, "id");
  ASSERT_TRUE(PostApi(cookie,
                      "/api/gates/" + std::to_string(deny_gate_id) +
                          "/deny",
                      "", &response));
  ASSERT_EQ(response.status, 200u);
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", denied_task,
                               "failed", std::chrono::seconds(10)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [denied_task](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "gate_denied")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return id != nullptr && id->is_int64() &&
               id->get_int64() == denied_task;
      },
      std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
}

TEST_F(HubBlackBoxTest, WorkerTaskFailureAndTimeout) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string worktree_root = temp_dir_ + "/worktrees";

  ASSERT_TRUE(StartWorker(
      "run", {"--runtime-command", agent_hub::tests::g_worker_bin,
              "--runtime-arg", "once", "--worktree-root", worktree_root,
              "--repo", "demo=" + repo_path, "--git-command", git_path,
              "--task-poll-ms", "50", "--task-request-timeout-ms", "3000",
              "--lease-ttl-ms", "2000", "--task-timeout-ms", "8000"}))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);
  std::int64_t failed_task = 0;
  ASSERT_TRUE(CreateTask(cookie, "Failing runtime", "demo", {}, {"src/**"},
                         &failed_task));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", failed_task,
                               "failed", std::chrono::seconds(15)))
      << ReadFileOrEmpty(worker_log_path_);
  boost::json::object failed_event;
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [failed_task](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "task_failed")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return payload != nullptr && id != nullptr && id->is_int64() &&
               id->get_int64() == failed_task &&
               HasStringField(*payload, "reason", "exit_code_2");
      },
      std::chrono::seconds(5), &failed_event))
      << ReadFileOrEmpty(worker_log_path_);

  worker_process_.Stop(false);
  std::error_code spool_ec;
  std::filesystem::remove(spool_path_, spool_ec);
#ifdef _WIN32
  const std::string sleeper = FindExecutableOnPath("ping");
  std::vector<std::string> runtime_args = {"--runtime-arg", "-n",
                                           "--runtime-arg", "15",
                                           "--runtime-arg", "127.0.0.1"};
#else
  const std::string sleeper = FindExecutableOnPath("sleep");
  std::vector<std::string> runtime_args = {"--runtime-arg", "15"};
#endif
  ASSERT_FALSE(sleeper.empty());
  std::vector<std::string> timeout_worker_args = {
      "--runtime-command", sleeper,
      "--worktree-root", worktree_root,
      "--repo", "demo=" + repo_path,
      "--git-command", git_path,
      "--task-poll-ms", "50",
      "--task-request-timeout-ms", "3000",
      "--lease-ttl-ms", "2000",
      "--task-timeout-ms", "400",
  };
  timeout_worker_args.insert(timeout_worker_args.end(),
                             runtime_args.begin(), runtime_args.end());
  ASSERT_TRUE(StartWorker("run", timeout_worker_args, kWorkerTokenB,
                          "machine-b"))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-b",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);
  std::int64_t timeout_task = 0;
  ASSERT_TRUE(CreateTask(cookie, "Timeout runtime", "demo", {}, {"src/**"},
                         &timeout_task));
  const auto timeout_start = std::chrono::steady_clock::now();
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", timeout_task,
                               "failed", std::chrono::seconds(15)))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_LT(std::chrono::steady_clock::now() - timeout_start,
            std::chrono::seconds(10));
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-b",
      [timeout_task](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "task_failed")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return payload != nullptr && id != nullptr && id->is_int64() &&
               id->get_int64() == timeout_task &&
               HasStringField(*payload, "reason", "operation_timeout");
      },
      std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
}

TEST_F(HubBlackBoxTest, WorkerCancellationKillsRunningOperation) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string worktree_root = temp_dir_ + "/worktrees";
#ifdef _WIN32
  const std::string sleeper = FindExecutableOnPath("ping");
  std::vector<std::string> runtime_args = {"--runtime-arg", "-n",
                                           "--runtime-arg", "15",
                                           "--runtime-arg", "127.0.0.1"};
#else
  const std::string sleeper = FindExecutableOnPath("sleep");
  std::vector<std::string> runtime_args = {"--runtime-arg", "15"};
#endif
  ASSERT_FALSE(sleeper.empty());
  std::vector<std::string> worker_args = {
      "--runtime-command", sleeper,
      "--worktree-root", worktree_root,
      "--repo", "demo=" + repo_path,
      "--git-command", git_path,
      "--task-poll-ms", "50",
      "--task-request-timeout-ms", "3000",
      "--lease-ttl-ms", "5000",
      "--task-timeout-ms", "60000",
  };
  worker_args.insert(worker_args.end(), runtime_args.begin(),
                     runtime_args.end());
  ASSERT_TRUE(StartWorker("run", worker_args))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);
  std::int64_t task_id = 0;
  ASSERT_TRUE(CreateTask(cookie, "Cancel running", "demo", {}, {"src/**"},
                         &task_id));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id, "running",
                               std::chrono::seconds(10)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "runtime_started")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return id != nullptr && id->is_int64() && id->get_int64() == task_id;
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(worker_log_path_);

  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_id) + "/cancel",
                      "", &response));
  ASSERT_EQ(response.status, 200u);
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id,
                               "cancelled", std::chrono::seconds(5)));
  const auto cancel_time = std::chrono::steady_clock::now();
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "operation_cancelled")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return payload != nullptr && id != nullptr && id->is_int64() &&
               id->get_int64() == task_id &&
               StringFieldOrEmpty(*payload, "reason")
                   .starts_with("lease_revoked");
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_LT(std::chrono::steady_clock::now() - cancel_time,
            std::chrono::seconds(8));
  boost::json::object lease_event;
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "lease_acquired")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return id != nullptr && id->is_int64() && id->get_int64() == task_id;
      },
      std::chrono::seconds(5), &lease_event));
  const boost::json::object* lease_payload = EventPayload(lease_event);
  ASSERT_NE(lease_payload, nullptr);
  const std::int64_t lease_id = IntField(*lease_payload, "lease_id");
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", lease_id,
                               "released", std::chrono::seconds(5)));
}

TEST_F(HubBlackBoxTest, WorkerRequiresShellCapabilityForShellArgv) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  const std::string git_path = FindExecutableOnPath("git");
  const std::string bash_path = FindExecutableOnPath("bash");
  ASSERT_FALSE(git_path.empty());
  ASSERT_FALSE(bash_path.empty());
  const std::string repo_path = temp_dir_ + "/repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string worktree_root = temp_dir_ + "/worktrees";

  ASSERT_TRUE(StartWorker(
      "run", {"--runtime-command", bash_path, "--runtime-arg", "-c",
              "--runtime-arg", "echo shell-ok", "--worktree-root",
              worktree_root, "--repo", "demo=" + repo_path,
              "--git-command", git_path, "--task-poll-ms", "50",
              "--task-request-timeout-ms", "3000", "--lease-ttl-ms",
              "2000", "--task-timeout-ms", "8000"}))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  std::int64_t refused_task = 0;
  ASSERT_TRUE(CreateTask(cookie, "No shell capability", "demo", {},
                         {"src/**"}, &refused_task));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", refused_task,
                               "failed", std::chrono::seconds(10)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [refused_task](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "operation_refused")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return payload != nullptr && id != nullptr && id->is_int64() &&
               id->get_int64() == refused_task &&
               HasStringField(*payload, "code", "shell_capability_missing");
      },
      std::chrono::seconds(5)));

  std::int64_t allowed_task = 0;
  ASSERT_TRUE(CreateTask(cookie, "Shell capability", "demo",
                         {"shell:bash"}, {"src/**"}, &allowed_task));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", allowed_task,
                               "done", std::chrono::seconds(10)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [allowed_task](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "runtime_output")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return payload != nullptr && id != nullptr && id->is_int64() &&
               id->get_int64() == allowed_task &&
               HasStringField(*payload, "stream", "stdout") &&
               StringFieldOrEmpty(*payload, "text").find("shell-ok") !=
                   std::string::npos;
      },
      std::chrono::seconds(5)));
}

TEST_F(HubBlackBoxTest, WorkerReportsBranchProgressPushesAndAuditsAcceptedPush) {
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/repo";
  const std::string bare_path = temp_dir_ + "/remote.git";
  ASSERT_TRUE(InitBareRemoteWithSeed(git_path, repo_path, bare_path));
  const std::string worktree_root = temp_dir_ + "/worktrees";
  const std::string initial_log = temp_dir_ + "/initial_head.log";
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "-C", repo_path, "rev-parse", "HEAD"}, initial_log));
  const std::string initial_head = TrimWhitespace(ReadFileOrEmpty(initial_log));
  ASSERT_FALSE(initial_head.empty());

  process_.Stop(false);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--git-repo", "demo=" + bare_path}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());

  ASSERT_TRUE(StartWorker(
      "run", {"--runtime-command", git_path, "--runtime-arg", "commit",
              "--runtime-arg", "--allow-empty", "--runtime-arg", "-m",
              "--runtime-arg", "agent progress", "--worktree-root",
              worktree_root, "--repo", "demo=" + repo_path, "--git-command",
              git_path, "--push-remote", "origin", "--branch-report-ms", "100",
              "--task-poll-ms", "50", "--task-request-timeout-ms", "3000",
              "--lease-ttl-ms", "2000", "--task-timeout-ms", "8000"}))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  std::int64_t task_id = 0;
  ASSERT_TRUE(
      CreateTask(cookie, "Push progress", "demo", {}, {"src/**"}, &task_id));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id, "done",
                               std::chrono::seconds(20)))
      << ReadFileOrEmpty(worker_log_path_) << "\n"
      << ReadFileOrEmpty(log_path_);
  const std::string expected_branch =
      "agent/machine-a-" + std::to_string(task_id);

  boost::json::object progress_event;
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id, expected_branch](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "branch_progress")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        if (payload == nullptr) {
          return false;
        }
        const boost::json::value* id = payload->if_contains("task_id");
        const boost::json::value* changed = payload->if_contains("changed");
        return id != nullptr && id->is_int64() && id->get_int64() == task_id &&
               HasStringField(*payload, "repo", "demo") &&
               HasStringField(*payload, "branch", expected_branch) &&
               changed != nullptr && changed->is_bool() &&
               changed->get_bool();
      },
      std::chrono::seconds(10), &progress_event))
      << ReadFileOrEmpty(worker_log_path_);
  const boost::json::object* progress_payload = EventPayload(progress_event);
  ASSERT_NE(progress_payload, nullptr);
  const std::string head_commit =
      StringFieldOrEmpty(*progress_payload, "head_commit");
  ASSERT_FALSE(head_commit.empty());
  EXPECT_NE(head_commit, initial_head);

  boost::json::object pushed_event;
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id, expected_branch, &head_commit](
          const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "branch_pushed")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        if (payload == nullptr) {
          return false;
        }
        const boost::json::value* id = payload->if_contains("task_id");
        return id != nullptr && id->is_int64() && id->get_int64() == task_id &&
               HasStringField(*payload, "repo", "demo") &&
               HasStringField(*payload, "branch", expected_branch) &&
               HasStringField(*payload, "remote", "origin") &&
               HasStringField(*payload, "head_commit", head_commit);
      },
      std::chrono::seconds(10), &pushed_event))
      << ReadFileOrEmpty(worker_log_path_);

  ASSERT_TRUE(WaitForEventMatching(
      cookie, "hub-git",
      [task_id, expected_branch, &head_commit](
          const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "git_push_accepted")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        if (payload == nullptr) {
          return false;
        }
        const boost::json::value* id = payload->if_contains("task_id");
        return id != nullptr && id->is_int64() && id->get_int64() == task_id &&
               HasStringField(*payload, "repo", "demo") &&
               HasStringField(*payload, "branch", expected_branch) &&
               HasStringField(*payload, "ref",
                              "refs/heads/" + expected_branch) &&
               HasStringField(*payload, "machine_id", "machine-a") &&
               HasStringField(*payload, "new_commit", head_commit) &&
               HasStringField(*payload, "outcome", "accepted");
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(log_path_);

  const std::string verify_log = temp_dir_ + "/verify_head.log";
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "--git-dir", bare_path, "rev-parse", "--verify",
       "refs/heads/" + expected_branch},
      verify_log));
  EXPECT_EQ(TrimWhitespace(ReadFileOrEmpty(verify_log)), head_commit);
}

TEST_F(HubBlackBoxTest, HubGitHooksRejectProtectedInvalidAndForcedPushes) {
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/repo";
  const std::string bare_path = temp_dir_ + "/remote.git";
  ASSERT_TRUE(InitBareRemoteWithSeed(git_path, repo_path, bare_path));
  const std::string initial_log = temp_dir_ + "/initial_head.log";
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "-C", repo_path, "rev-parse", "HEAD"}, initial_log));
  const std::string initial_head = TrimWhitespace(ReadFileOrEmpty(initial_log));
  ASSERT_FALSE(initial_head.empty());

  process_.Stop(false);
  std::string error;
  ASSERT_TRUE(StartHub(port_, &error, kWorkerTokenA,
                       {"--git-repo", "demo=" + bare_path}))
      << error;
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  const std::string git_log = temp_dir_ + "/git_push.log";

  EXPECT_FALSE(RunProcessArgs(
      {git_path, "-C", repo_path, "push", "origin",
       "HEAD:refs/heads/feature/bad"},
      git_log));
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "hub-git",
      [](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "git_push_rejected")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        return payload != nullptr && HasStringField(*payload, "repo", "demo") &&
               HasStringField(*payload, "ref", "refs/heads/feature/bad") &&
               HasStringField(*payload, "reason", "branch_convention") &&
               HasStringField(*payload, "outcome", "rejected");
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(git_log) << "\n"
      << ReadFileOrEmpty(log_path_);
  boost::json::object hook_drift;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [](const boost::json::object& alert) {
        if (!HasStringField(alert, "type", "branch_drift") ||
            !HasStringField(alert, "state", "active") ||
            !HasStringField(alert, "branch", "feature/bad")) {
          return false;
        }
        const boost::json::value* details = alert.if_contains("details");
        return details != nullptr && details->is_object() &&
               HasStringField(details->as_object(), "source", "git_hook") &&
               HasStringField(details->as_object(), "repo", "demo") &&
               HasStringField(details->as_object(), "ref",
                              "refs/heads/feature/bad") &&
               HasStringField(details->as_object(), "reason",
                              "branch_convention");
      },
      std::chrono::seconds(2), &hook_drift))
      << ReadFileOrEmpty(git_log) << "\n"
      << ReadFileOrEmpty(log_path_);
  EXPECT_EQ(IntField(hook_drift, "trigger_count"), 1);
  const std::int64_t hook_drift_id = IntField(hook_drift, "id");

  ASSERT_TRUE(RunProcessArgs(
      {git_path, "-C", repo_path, "checkout", "-b", "agent/machine-a-77"},
      git_log));
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "-C", repo_path, "commit", "--allow-empty", "-m",
       "agent commit"},
      git_log));
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "-C", repo_path, "push", "origin", "agent/machine-a-77"},
      git_log))
      << ReadFileOrEmpty(git_log);
  const std::string old_agent_log = temp_dir_ + "/old_agent_head.log";
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "--git-dir", bare_path, "rev-parse", "--verify",
       "refs/heads/agent/machine-a-77"},
      old_agent_log));
  const std::string old_agent_head =
      TrimWhitespace(ReadFileOrEmpty(old_agent_log));
  ASSERT_FALSE(old_agent_head.empty());
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "hub-git",
      [](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "git_push_accepted")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* task_id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return payload != nullptr && task_id != nullptr &&
               task_id->is_int64() && task_id->get_int64() == 77 &&
               HasStringField(*payload, "machine_id", "machine-a") &&
               HasStringField(*payload, "branch", "agent/machine-a-77");
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(log_path_);

  ASSERT_TRUE(RunProcessArgs(
      {git_path, "-C", repo_path, "checkout", "main"}, git_log));
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "-C", repo_path, "commit", "--allow-empty", "-m",
       "divergent commit"},
      git_log));
  EXPECT_FALSE(RunProcessArgs(
      {git_path, "-C", repo_path, "push", "--force", "origin",
       "HEAD:refs/heads/agent/machine-a-77"},
      git_log));
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "hub-git",
      [](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "git_push_rejected")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        return payload != nullptr &&
               HasStringField(*payload, "ref",
                              "refs/heads/agent/machine-a-77") &&
               HasStringField(*payload, "reason", "non_fast_forward");
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(git_log) << "\n"
      << ReadFileOrEmpty(log_path_);
  const std::string after_force_log = temp_dir_ + "/after_force.log";
  boost::json::object force_drift;
  ASSERT_TRUE(WaitForAlert(
      cookie,
      [hook_drift_id](const boost::json::object& alert) {
        if (!HasStringField(alert, "type", "branch_drift") ||
            !HasStringField(alert, "state", "active") ||
            IntField(alert, "id") == hook_drift_id) {
          return false;
        }
        const boost::json::value* details = alert.if_contains("details");
        return details != nullptr && details->is_object() &&
               HasStringField(details->as_object(), "source", "git_hook") &&
               HasStringField(details->as_object(), "ref",
                              "refs/heads/agent/machine-a-77") &&
               HasStringField(details->as_object(), "reason",
                              "non_fast_forward");
      },
      std::chrono::seconds(2), &force_drift));
  EXPECT_EQ(IntField(force_drift, "trigger_count"), 1);
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "--git-dir", bare_path, "rev-parse", "--verify",
       "refs/heads/agent/machine-a-77"},
      after_force_log));
  EXPECT_EQ(TrimWhitespace(ReadFileOrEmpty(after_force_log)), old_agent_head);

  EXPECT_FALSE(RunProcessArgs(
      {git_path, "-C", repo_path, "push", "origin", "main"}, git_log));
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "hub-git",
      [](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "git_push_rejected")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        return payload != nullptr &&
               HasStringField(*payload, "ref", "refs/heads/main") &&
               HasStringField(*payload, "reason", "protected_branch");
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(git_log) << "\n"
      << ReadFileOrEmpty(log_path_);
  const std::string main_log = temp_dir_ + "/main_head.log";
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "--git-dir", bare_path, "rev-parse", "--verify",
       "refs/heads/main"},
      main_log));
  EXPECT_EQ(TrimWhitespace(ReadFileOrEmpty(main_log)), initial_head);
}

TEST_F(HubBlackBoxTest, WorkerFailsTaskWhenBranchPushFails) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string worktree_root = temp_dir_ + "/worktrees";

  ASSERT_TRUE(StartWorker(
      "run", {"--runtime-command", git_path, "--runtime-arg", "commit",
              "--runtime-arg", "--allow-empty", "--runtime-arg", "-m",
              "--runtime-arg", "agent progress", "--worktree-root",
              worktree_root, "--repo", "demo=" + repo_path, "--git-command",
              git_path, "--push-remote", "origin", "--task-poll-ms", "50",
              "--task-request-timeout-ms", "3000", "--lease-ttl-ms", "2000",
              "--task-timeout-ms", "8000"}))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  std::int64_t task_id = 0;
  ASSERT_TRUE(
      CreateTask(cookie, "Push fails", "demo", {}, {"src/**"}, &task_id));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id, "failed",
                               std::chrono::seconds(20)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "branch_push_failed")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return payload != nullptr && id != nullptr && id->is_int64() &&
               id->get_int64() == task_id &&
               HasStringField(*payload, "repo", "demo") &&
               HasStringField(*payload, "remote", "origin") &&
               !StringFieldOrEmpty(*payload, "error").empty();
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "task_failed")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return payload != nullptr && id != nullptr && id->is_int64() &&
               id->get_int64() == task_id &&
               HasStringField(*payload, "reason", "push_failed");
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(worker_log_path_);
}

TEST_F(HubBlackBoxTest, HubRefusesUnmanagedGitHookAndNonBareRepo) {
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/repo";
  const std::string bare_path = temp_dir_ + "/remote.git";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string git_log = temp_dir_ + "/git_init.log";
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "init", "--bare", "--initial-branch=main", bare_path},
      git_log));

  std::error_code ec;
  std::filesystem::create_directories(bare_path + "/hooks", ec);
  ASSERT_FALSE(ec);
  {
    std::ofstream hook(bare_path + "/hooks/pre-receive");
    ASSERT_TRUE(hook.good());
    hook << "#!/bin/sh\nexit 0\n";
  }

  const std::string hub_log = temp_dir_ + "/hook_hub.log";
  ChildProcess hub;
  ASSERT_TRUE(hub.Start(
      {agent_hub::tests::g_hub_bin, "--bind", "127.0.0.1", "--port",
       std::to_string(PickFreePort()), "--db", temp_dir_ + "/hook_hub.sqlite3",
       "--operator-token", kOperatorToken, "--worker-token",
       std::string("machine-a=") + kWorkerTokenA, "--git-repo",
       "demo=" + bare_path},
      hub_log));
  int exit_code = 0;
  ASSERT_TRUE(hub.WaitForExit(std::chrono::seconds(10), &exit_code))
      << ReadFileOrEmpty(hub_log);
  EXPECT_NE(exit_code, 0);
  EXPECT_NE(ReadFileOrEmpty(hub_log).find("unmanaged pre-receive hook"),
            std::string::npos);

  const std::string non_bare_log = temp_dir_ + "/non_bare_hub.log";
  ChildProcess non_bare_hub;
  ASSERT_TRUE(non_bare_hub.Start(
      {agent_hub::tests::g_hub_bin, "--bind", "127.0.0.1", "--port",
       std::to_string(PickFreePort()), "--db",
       temp_dir_ + "/non_bare_hub.sqlite3", "--operator-token", kOperatorToken,
       "--worker-token", std::string("machine-a=") + kWorkerTokenA,
       "--git-repo", "demo=" + repo_path},
      non_bare_log));
  exit_code = 0;
  ASSERT_TRUE(non_bare_hub.WaitForExit(std::chrono::seconds(10), &exit_code))
      << ReadFileOrEmpty(non_bare_log);
  EXPECT_NE(exit_code, 0);
  EXPECT_NE(ReadFileOrEmpty(non_bare_log).find("not a bare repository"),
            std::string::npos);
}

TEST_F(HubBlackBoxTest, WorkerRejectsSshPushRemoteWithoutDeployKey) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string git_log = temp_dir_ + "/git_remote.log";
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "-C", repo_path, "remote", "add", "origin",
       "git@example.invalid:demo.git"},
      git_log));
  const std::string worktree_root = temp_dir_ + "/worktrees";

  ASSERT_TRUE(StartWorker(
      "run", {"--runtime-command", git_path, "--runtime-arg", "commit",
              "--runtime-arg", "--allow-empty", "--runtime-arg", "-m",
              "--runtime-arg", "agent progress", "--worktree-root",
              worktree_root, "--repo", "demo=" + repo_path, "--git-command",
              git_path, "--push-remote", "origin", "--task-poll-ms", "50",
              "--task-request-timeout-ms", "3000", "--lease-ttl-ms", "2000",
              "--task-timeout-ms", "8000"}))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  std::int64_t task_id = 0;
  ASSERT_TRUE(
      CreateTask(cookie, "SSH push rejected", "demo", {}, {"src/**"},
                 &task_id));
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id, "failed",
                               std::chrono::seconds(20)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "branch_push_failed")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return payload != nullptr && id != nullptr && id->is_int64() &&
               id->get_int64() == task_id &&
               StringFieldOrEmpty(*payload, "error")
                       .find("ssh push remote requires") !=
                   std::string::npos;
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(worker_log_path_);
}

TEST_F(HubBlackBoxTest,
       CheckpointExportImportCreatesNewSessionAndReportsDroppedFields) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string worktree_root = temp_dir_ + "/worktrees";

  ASSERT_TRUE(StartWorker(
      "run", {"--runtime-command", agent_hub::tests::g_worker_bin,
              "--runtime-arg", "--help", "--worktree-root", worktree_root,
              "--repo", "demo=" + repo_path, "--git-command", git_path,
              "--task-poll-ms", "50", "--task-request-timeout-ms", "3000",
              "--lease-ttl-ms", "2000", "--task-timeout-ms", "8000"}))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  std::int64_t task_id = 0;
  ASSERT_TRUE(
      CreateTask(cookie, "Handoff task", "demo", {}, {"src/**"},
                 &task_id));
  boost::json::object task;
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id, "done",
                               std::chrono::seconds(15), &task))
      << ReadFileOrEmpty(worker_log_path_) << "\n"
      << ReadFileOrEmpty(log_path_);
  const std::string source_session = StringField(task, "owner_session");
  ASSERT_FALSE(source_session.empty());

  HttpResponse response;
  boost::json::object message_payload;
  message_payload["role"] = "user";
  message_payload["content"] = "please fix the bug";
  message_payload["reasoning"] = "hidden chain of thought";
  boost::json::array message_files;
  message_files.push_back("src/a.cc");
  message_payload["files"] = std::move(message_files);
  ASSERT_TRUE(PostWorkerEvent(source_session, "message",
                              boost::json::value(message_payload), &response));
  ASSERT_EQ(response.status, 200u);

  boost::json::object tool_payload;
  tool_payload["tool"] = "shell";
  tool_payload["summary"] = "ran the test suite";
  tool_payload["arguments"] = "ctest";
  tool_payload["cache"] = "prompt-cache-state";
  ASSERT_TRUE(PostWorkerEvent(source_session, "tool_call",
                              boost::json::value(tool_payload), &response));
  ASSERT_EQ(response.status, 200u);

  boost::json::object files_payload;
  boost::json::array touched;
  touched.push_back("src/a.cc");
  touched.push_back("src/b.cc");
  files_payload["files"] = std::move(touched);
  ASSERT_TRUE(PostWorkerEvent(source_session, "files_touched",
                              boost::json::value(files_payload), &response));
  ASSERT_EQ(response.status, 200u);

  boost::json::object block_content_payload;
  block_content_payload["role"] = "user";
  boost::json::array blocks;
  boost::json::object block;
  block["type"] = "text";
  block["text"] = "structured content block";
  blocks.push_back(std::move(block));
  block_content_payload["content"] = std::move(blocks);
  ASSERT_TRUE(PostWorkerEvent(source_session, "message",
                              boost::json::value(block_content_payload),
                              &response));
  ASSERT_EQ(response.status, 200u);

  boost::json::object roleless_payload;
  roleless_payload["role"] = "";
  roleless_payload["content"] = "roleless text";
  ASSERT_TRUE(PostWorkerEvent(source_session, "message",
                              boost::json::value(roleless_payload), &response));
  ASSERT_EQ(response.status, 200u);

  boost::json::object bad_files_payload;
  bad_files_payload["files"] = "not-an-array";
  ASSERT_TRUE(PostWorkerEvent(source_session, "files_touched",
                              boost::json::value(bad_files_payload),
                              &response));
  ASSERT_EQ(response.status, 200u);

  boost::json::object final_payload;
  final_payload["role"] = "assistant";
  final_payload["content"] = "fixed and verified";
  ASSERT_TRUE(PostWorkerEvent(source_session, "message",
                              boost::json::value(final_payload), &response));
  ASSERT_EQ(response.status, 200u);
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "message")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        return payload != nullptr &&
               StringFieldOrEmpty(*payload, "content") ==
                   "fixed and verified";
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(worker_log_path_);

  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(task_id) + "/checkpoint",
                      "{\"system_prompt\":\"be concise\"}", &response));
  ASSERT_EQ(response.status, 200u)
      << response.body << "\n"
      << ReadFileOrEmpty(worker_log_path_) << "\n"
      << ReadFileOrEmpty(log_path_);
  const boost::json::object export_json = ParseObject(response.body);
  EXPECT_TRUE(BoolField(export_json, "ok"));
  const boost::json::object checkpoint =
      ObjectField(export_json, "checkpoint");
  const std::int64_t checkpoint_id = IntField(checkpoint, "id");
  ASSERT_GT(checkpoint_id, 0);
  EXPECT_EQ(IntField(checkpoint, "task_id"), task_id);
  EXPECT_EQ(StringField(checkpoint, "source_machine"), "machine-a");
  const boost::json::object payload = ObjectField(checkpoint, "payload");
  EXPECT_EQ(IntField(payload, "version"), 1);
  EXPECT_EQ(IntField(payload, "task_id"), task_id);
  EXPECT_EQ(StringField(payload, "source_machine"), "machine-a");
  EXPECT_EQ(StringField(payload, "system_prompt"), "be concise");
  const std::string note = StringField(payload, "dropped_fields_note");
  EXPECT_EQ(StringField(checkpoint, "dropped_fields_note"), note);
  EXPECT_NE(note.find("reasoning"), std::string::npos) << note;
  EXPECT_NE(note.find("cache"), std::string::npos) << note;
  EXPECT_NE(note.find("content"), std::string::npos) << note;
  EXPECT_NE(note.find("role"), std::string::npos) << note;
  EXPECT_NE(note.find("files"), std::string::npos) << note;

  const boost::json::value* messages = payload.if_contains("messages");
  ASSERT_NE(messages, nullptr);
  ASSERT_TRUE(messages->is_array());
  std::size_t user_index = messages->get_array().size();
  std::size_t tool_index = messages->get_array().size();
  std::size_t final_index = messages->get_array().size();
  bool saw_roleless_message = false;
  for (std::size_t i = 0; i < messages->get_array().size(); ++i) {
    const boost::json::value& item = messages->get_array()[i];
    ASSERT_TRUE(item.is_object());
    const boost::json::object& message = item.as_object();
    EXPECT_FALSE(StringFieldOrEmpty(message, "role").empty());
    if (StringFieldOrEmpty(message, "content") == "roleless text") {
      saw_roleless_message = true;
    }
    if (StringFieldOrEmpty(message, "role") == "user" &&
        StringFieldOrEmpty(message, "content") == "please fix the bug") {
      EXPECT_EQ(message.if_contains("reasoning"), nullptr);
      user_index = i;
    }
    if (StringFieldOrEmpty(message, "role") == "assistant" &&
        message.if_contains("tool_calls") != nullptr) {
      const boost::json::value* calls = message.if_contains("tool_calls");
      ASSERT_TRUE(calls != nullptr && calls->is_array());
      ASSERT_EQ(calls->get_array().size(), 1u);
      const boost::json::object call = calls->get_array()[0].as_object();
      if (StringFieldOrEmpty(call, "name") == "shell" &&
          StringFieldOrEmpty(call, "summary") == "ran the test suite") {
        tool_index = i;
      }
    }
    if (StringFieldOrEmpty(message, "role") == "assistant" &&
        StringFieldOrEmpty(message, "content") == "fixed and verified") {
      final_index = i;
    }
  }
  ASSERT_LT(user_index, messages->get_array().size());
  ASSERT_LT(tool_index, messages->get_array().size());
  ASSERT_LT(final_index, messages->get_array().size());
  EXPECT_LT(user_index, tool_index);
  EXPECT_LT(tool_index, final_index);
  EXPECT_FALSE(saw_roleless_message);

  const boost::json::value* files_touched =
      payload.if_contains("files_touched");
  ASSERT_NE(files_touched, nullptr);
  ASSERT_TRUE(files_touched->is_array());
  std::size_t a_count = 0;
  bool saw_b = false;
  for (const boost::json::value& item : files_touched->get_array()) {
    ASSERT_TRUE(item.is_string());
    if (item.as_string() == "src/a.cc") {
      ++a_count;
    } else if (item.as_string() == "src/b.cc") {
      saw_b = true;
    }
  }
  EXPECT_EQ(a_count, 1u);
  EXPECT_TRUE(saw_b);
  EXPECT_EQ(files_touched->get_array().size(), 2u);

  boost::json::value checkpoints_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/checkpoints", &checkpoints_value));
  ASSERT_TRUE(checkpoints_value.is_array());
  bool listed_checkpoint = false;
  for (const boost::json::value& item : checkpoints_value.get_array()) {
    if (item.is_object() &&
        IntField(item.as_object(), "id") == checkpoint_id) {
      listed_checkpoint = true;
      EXPECT_EQ(IntField(item.as_object(), "task_id"), task_id);
    }
  }
  EXPECT_TRUE(listed_checkpoint);

  const std::string import_path = "/api/checkpoints/" +
                                  std::to_string(checkpoint_id) +
                                  "/import";
  ASSERT_TRUE(PostApi(cookie, import_path, "{}", &response));
  EXPECT_EQ(response.status, 400u);
  ASSERT_TRUE(PostApi(cookie, import_path,
                      "{\"machine_id\":\"bad id\"}", &response));
  EXPECT_EQ(response.status, 400u);
  ASSERT_TRUE(PostApi(cookie,
                      "/api/checkpoints/999999/import",
                      "{\"machine_id\":\"machine-b\"}", &response));
  EXPECT_EQ(response.status, 404u);
  ASSERT_TRUE(PostApi(cookie, import_path,
                      "{\"machine_id\":\"machine-b\"}", &response));
  EXPECT_EQ(response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "worker_offline");
  ASSERT_TRUE(PostApi(cookie, "/api/tasks/notanid/checkpoint", "",
                      &response));
  EXPECT_EQ(response.status, 404u);
  ASSERT_TRUE(PostApi(cookie, "/api/tasks/999999/checkpoint", "",
                      &response));
  EXPECT_EQ(response.status, 404u);

  worker_process_.Stop(false);
  std::error_code remove_ec;
  std::filesystem::remove(spool_path_, remove_ec);
  const std::string source_events_path =
      "/api/events?limit=500&machine_id=machine-a&session_id=" +
      source_session;
  boost::json::value source_before;
  ASSERT_TRUE(GetApiJson(cookie, source_events_path, &source_before));
  ASSERT_TRUE(source_before.is_array());
  const std::size_t source_count = source_before.get_array().size();
  ASSERT_TRUE(StartWorker("run", {}, kWorkerTokenB, "machine-b"))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-b",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(PostApi(cookie, import_path,
                      "{\"machine_id\":\"machine-b\"}", &response));
  ASSERT_EQ(response.status, 200u)
      << response.body << "\n"
      << ReadFileOrEmpty(worker_log_path_) << "\n"
      << ReadFileOrEmpty(log_path_);
  const boost::json::object import_json = ParseObject(response.body);
  EXPECT_TRUE(BoolField(import_json, "ok"));
  EXPECT_EQ(IntField(import_json, "checkpoint_id"), checkpoint_id);
  EXPECT_EQ(IntField(import_json, "task_id"), task_id);
  EXPECT_EQ(StringField(import_json, "source_machine"), "machine-a");
  EXPECT_EQ(StringField(import_json, "machine_id"), "machine-b");
  EXPECT_EQ(StringField(import_json, "dropped_fields_note"), note);
  const std::string target_session = StringField(import_json, "session_id");
  ASSERT_FALSE(target_session.empty());
  EXPECT_NE(target_session.find("machine-b"), std::string::npos);

  boost::json::object imported_event;
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-b",
      [&target_session](const boost::json::object& event) {
        return HasStringField(event, "event_type", "session_imported") &&
               StringFieldOrEmpty(event, "session_id") == target_session;
      },
      std::chrono::seconds(10), &imported_event))
      << ReadFileOrEmpty(worker_log_path_);
  const boost::json::object* import_payload = EventPayload(imported_event);
  ASSERT_NE(import_payload, nullptr);
  EXPECT_EQ(IntField(*import_payload, "checkpoint_id"), checkpoint_id);
  EXPECT_EQ(IntField(*import_payload, "task_id"), task_id);
  EXPECT_EQ(StringField(*import_payload, "source_machine"), "machine-a");
  const boost::json::object imported_checkpoint =
      ObjectField(*import_payload, "checkpoint");
  EXPECT_EQ(IntField(imported_checkpoint, "task_id"), task_id);
  EXPECT_EQ(StringField(imported_checkpoint, "source_machine"), "machine-a");
  EXPECT_EQ(StringField(imported_checkpoint, "system_prompt"), "be concise");
  EXPECT_EQ(StringField(imported_checkpoint, "dropped_fields_note"), note);

  ASSERT_TRUE(PostApi(cookie, import_path,
                      "{\"machine_id\":\"machine-b\"}", &response));
  ASSERT_EQ(response.status, 200u)
      << response.body << "\n"
      << ReadFileOrEmpty(worker_log_path_) << "\n"
      << ReadFileOrEmpty(log_path_);
  const boost::json::object second_import = ParseObject(response.body);
  EXPECT_TRUE(BoolField(second_import, "ok"));
  EXPECT_EQ(IntField(second_import, "checkpoint_id"), checkpoint_id);
  const std::string second_session = StringField(second_import, "session_id");
  ASSERT_FALSE(second_session.empty());
  EXPECT_NE(second_session, target_session);
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-b",
      [&second_session](const boost::json::object& event) {
        return HasStringField(event, "event_type", "session_imported") &&
               StringFieldOrEmpty(event, "session_id") == second_session;
      },
      std::chrono::seconds(10)))
      << ReadFileOrEmpty(worker_log_path_);

  boost::json::value sessions_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/sessions", &sessions_value));
  ASSERT_TRUE(sessions_value.is_array());
  bool found_new_session = false;
  bool found_second_session = false;
  bool found_source_session = false;
  for (const boost::json::value& item : sessions_value.get_array()) {
    if (!item.is_object()) {
      continue;
    }
    const boost::json::object& session = item.as_object();
    if (StringFieldOrEmpty(session, "machine_id") == "machine-b" &&
        StringFieldOrEmpty(session, "session_id") == target_session) {
      found_new_session = true;
    }
    if (StringFieldOrEmpty(session, "machine_id") == "machine-b" &&
        StringFieldOrEmpty(session, "session_id") == second_session) {
      found_second_session = true;
    }
    if (StringFieldOrEmpty(session, "machine_id") == "machine-a" &&
        StringFieldOrEmpty(session, "session_id") == source_session) {
      found_source_session = true;
    }
  }
  EXPECT_TRUE(found_new_session);
  EXPECT_TRUE(found_second_session);
  EXPECT_TRUE(found_source_session);

  boost::json::value source_after;
  ASSERT_TRUE(GetApiJson(cookie, source_events_path, &source_after));
  ASSERT_TRUE(source_after.is_array());
  EXPECT_EQ(source_after.get_array().size(), source_count);
  boost::json::value tasks_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/tasks", &tasks_value));
  ASSERT_TRUE(tasks_value.is_array());
  bool task_still_done = false;
  for (const boost::json::value& item : tasks_value.get_array()) {
    if (item.is_object() && IntField(item.as_object(), "id") == task_id) {
      task_still_done =
          StringFieldOrEmpty(item.as_object(), "state") == "done";
    }
  }
  EXPECT_TRUE(task_still_done);

  std::int64_t unclaimed_task = 0;
  ASSERT_TRUE(CreateTask(cookie, "Unclaimed task", "demo", {"missing-cap"},
                         {"src/**"}, &unclaimed_task));
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(unclaimed_task) +
                          "/checkpoint",
                      "", &response));
  EXPECT_EQ(response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "session_unavailable");

  worker_process_.Stop(false);
  WsClient raw_worker;
  ASSERT_TRUE(
      ConnectAndRegisterWorker(&raw_worker, kWorkerTokenB, "machine-b"))
      << ReadFileOrEmpty(log_path_);
  struct RejectedImportResult {
    int status = 0;
    std::string body;
    std::string request_type;
    std::string correlation_id;
    bool got_request = false;
    bool sent_response = false;
  };
  auto run_rejected_import = [&](const std::string& code,
                                 const std::string& message) {
    RejectedImportResult result;
    std::thread thread([&]() {
      HttpResponse raw_response;
      if (PostApi(cookie, import_path,
                  "{\"machine_id\":\"machine-b\"}", &raw_response)) {
        result.status = static_cast<int>(raw_response.status);
        result.body = raw_response.body;
      }
    });
    std::string frame;
    result.got_request = raw_worker.Recv(&frame);
    boost::json::object request;
    if (result.got_request) {
      request = ParseObject(frame);
      result.request_type = StringFieldOrEmpty(request, "type");
      result.correlation_id = StringFieldOrEmpty(request, "correlation_id");
    }
    boost::json::object error_frame;
    error_frame["type"] = "checkpoint_imported";
    error_frame["ok"] = false;
    error_frame["code"] = code;
    error_frame["message"] = message;
    error_frame["correlation_id"] = result.correlation_id;
    result.sent_response =
        raw_worker.Send(protocol::SerializeJson(error_frame));
    thread.join();
    return result;
  };
  const RejectedImportResult invalid_result =
      run_rejected_import("invalid_checkpoint_import", "simulated rejection");
  ASSERT_TRUE(invalid_result.got_request);
  ASSERT_TRUE(invalid_result.sent_response);
  EXPECT_EQ(invalid_result.request_type, "checkpoint_import_request");
  EXPECT_FALSE(invalid_result.correlation_id.empty());
  EXPECT_EQ(invalid_result.status, 502);
  EXPECT_EQ(StringField(ParseObject(invalid_result.body), "error"),
            "invalid_worker_response");

  const RejectedImportResult spool_result =
      run_rejected_import("spool_error", "disk full");
  ASSERT_TRUE(spool_result.got_request);
  ASSERT_TRUE(spool_result.sent_response);
  EXPECT_EQ(spool_result.status, 500);
  EXPECT_EQ(StringField(ParseObject(spool_result.body), "error"),
            "store_error");

  int timeout_status = 0;
  std::string timeout_body;
  std::thread timeout_thread([&]() {
    HttpResponse raw_response;
    if (PostApi(cookie, import_path,
                "{\"machine_id\":\"machine-b\"}", &raw_response)) {
      timeout_status = static_cast<int>(raw_response.status);
      timeout_body = raw_response.body;
    }
  });
  std::string timeout_frame;
  const bool got_timeout_request = raw_worker.Recv(&timeout_frame);
  timeout_thread.join();
  ASSERT_TRUE(got_timeout_request);
  const boost::json::object timeout_request = ParseObject(timeout_frame);
  EXPECT_EQ(StringField(timeout_request, "type"),
            "checkpoint_import_request");
  EXPECT_EQ(timeout_status, 504);
  EXPECT_EQ(StringField(ParseObject(timeout_body), "error"), "worker_timeout");
}

TEST_F(HubBlackBoxTest, AttachModeBindsSessionAndCompletesOnShutdown) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());

  ASSERT_TRUE(StartWorker("run", {"--lease-ttl-ms", "1200"}));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::milliseconds(5000), nullptr));

  WsClient holder;
  ASSERT_TRUE(ConnectWorker(&holder, kWorkerTokenA));
  ASSERT_TRUE(holder.Send(MakeHelloWithCapabilities(
      "machine-a", {"lease:holder", "os:test", "shell:bash"})));
  std::string frame;
  ASSERT_TRUE(holder.Recv(&frame));
  ASSERT_EQ(StringField(ParseObject(frame), "type"), "welcome");

  std::int64_t lease_task = 0;
  ASSERT_TRUE(CreateTask(cookie, "Hold demo lease", "demo",
                         {"lease:holder"}, {"holder/**"}, &lease_task));
  boost::json::object holder_response;
  ASSERT_TRUE(RequestJson(
      &holder, ClaimTaskFrame(lease_task, "holder-session"),
      &holder_response));
  ASSERT_EQ(StringField(holder_response, "type"), "task_claimed");
  ASSERT_EQ(StringField(ObjectField(holder_response, "task"), "owner_machine"),
            "machine-a");
  const std::int64_t held_lease = AcquireLease(
      &holder, lease_task, "demo", "src/**", 90000, "holder-session");
  ASSERT_GT(held_lease, 0);

  std::int64_t task_id = 0;
  std::string attach_code;
  ASSERT_TRUE(CreateAttachTask(cookie, "Attach manual runtime", "demo",
                               {"os:test"}, {"src/main.cc"}, &task_id,
                               &attach_code));
  EXPECT_EQ(attach_code.size(), 32u);
  boost::json::value task_list;
  ASSERT_TRUE(GetApiJson(cookie, "/api/tasks", &task_list));
  ASSERT_TRUE(task_list.is_array());
  bool task_listed = false;
  for (const boost::json::value& item : task_list.get_array()) {
    if (!item.is_object() || IntField(item.as_object(), "id") != task_id) {
      continue;
    }
    task_listed = true;
    EXPECT_EQ(StringField(item.as_object(), "execution_mode"), "attach");
    EXPECT_EQ(StringField(item.as_object(), "state"), "pending");
    EXPECT_EQ(item.as_object().if_contains("attach_code_hash"), nullptr);
    const boost::json::object pending_capabilities =
        ObjectField(item.as_object(), "capabilities");
    EXPECT_TRUE(BoolField(pending_capabilities, "can_cancel"));
    EXPECT_TRUE(BoolField(pending_capabilities, "attach_code"));
    EXPECT_FALSE(BoolField(pending_capabilities, "can_prompt"));
    EXPECT_FALSE(BoolField(pending_capabilities, "workspace_files"));
    EXPECT_TRUE(BoolField(pending_capabilities, "inbox_messages"));
  }
  EXPECT_TRUE(task_listed);

  HttpResponse response;
  ASSERT_TRUE(PostApi(
      cookie, "/api/tasks/" + std::to_string(task_id) + "/attach-code", "",
      &response));
  ASSERT_EQ(response.status, 200u);
  const std::string rotated_code =
      StringField(ParseObject(response.body), "attach_code");
  ASSERT_EQ(rotated_code.size(), 32u);
  ASSERT_NE(rotated_code, attach_code);

  ASSERT_TRUE(PostWorkerAttach(worker_ingest_port_, attach_code,
                               "attach-session-1", "pi", "manual run",
                               &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_attach_code");

  ASSERT_TRUE(PostWorkerAttach(worker_ingest_port_, rotated_code,
                               "attach-session-1", "pi", "manual run",
                               &response));
  EXPECT_EQ(response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "lease_conflict");
  EXPECT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id, "pending",
                               std::chrono::seconds(2)));

  std::int64_t gpu_task = 0;
  std::string gpu_code;
  ASSERT_TRUE(CreateAttachTask(cookie, "Needs GPU", "demo", {"gpu:cuda"},
                               {"gpu/**"}, &gpu_task, &gpu_code));
  ASSERT_TRUE(PostWorkerAttach(worker_ingest_port_, gpu_code,
                               "gpu-session", "pi", "gpu run", &response));
  EXPECT_EQ(response.status, 409u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "capability_missing");
  EXPECT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", gpu_task, "pending",
                               std::chrono::seconds(2)));

  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(lease_task) + "/cancel",
                      "", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForItemState(cookie, "/api/leases", "id", held_lease,
                               "released", std::chrono::seconds(2)));

  ASSERT_TRUE(PostWorkerAttach(worker_ingest_port_, rotated_code,
                               "attach-session-1", "pi", "manual run",
                               &response));
  ASSERT_EQ(response.status, 200u);
  const boost::json::object attached = ParseObject(response.body);
  EXPECT_EQ(IntField(attached, "task_id"), task_id);
  EXPECT_EQ(StringField(attached, "session_id"), "attach-session-1");
  EXPECT_EQ(StringField(attached, "machine_id"), "machine-a");
  EXPECT_EQ(StringField(attached, "state"), "claimed");
  EXPECT_EQ(StringField(attached, "execution_mode"), "attach");
  EXPECT_EQ(StringField(attached, "branch"),
            "agent/machine-a-" + std::to_string(task_id));

  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id,
                               "running", std::chrono::seconds(5)));
  boost::json::object session;
  ASSERT_TRUE(WaitForSessionState(cookie, "machine-a", "attach-session-1",
                                  "active", std::chrono::seconds(5),
                                  &session));
  EXPECT_EQ(StringField(session, "runtime"), "pi");
  EXPECT_EQ(StringField(session, "label"), "manual run");
  EXPECT_EQ(StringField(session, "adapter"), "external-attach");
  const boost::json::object observed_capabilities =
      ObjectField(session, "capabilities");
  EXPECT_TRUE(BoolField(observed_capabilities, "view_events"));
  EXPECT_TRUE(BoolField(observed_capabilities, "inbox_messages"));
  EXPECT_FALSE(BoolField(observed_capabilities, "can_prompt"));
  EXPECT_FALSE(BoolField(observed_capabilities, "can_cancel"));
  EXPECT_FALSE(BoolField(observed_capabilities, "streaming_items"));
  EXPECT_FALSE(BoolField(observed_capabilities, "workspace_files"));

  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "task_attached")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return id != nullptr && id->is_int64() && id->get_int64() == task_id;
      },
      std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [](const boost::json::object& event) {
        return HasStringField(event, "event_type", "lease_acquired");
      },
      std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "lease_renewed")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return id != nullptr && id->is_int64() && id->get_int64() == task_id;
      },
      std::chrono::seconds(5)));

  std::int64_t busy_task = 0;
  std::string busy_code;
  ASSERT_TRUE(CreateAttachTask(cookie, "Busy check", "demo", {"os:test"},
                               {"src/other.cc"}, &busy_task, &busy_code));
  ASSERT_TRUE(PostWorkerAttach(worker_ingest_port_, busy_code,
                               "attach-session-2", "pi", "busy run",
                               &response));
  EXPECT_EQ(response.status, 503u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "worker_busy");
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(busy_task) + "/cancel",
                      "", &response));
  ASSERT_EQ(response.status, 200u);

  boost::json::object shutdown_payload;
  shutdown_payload["reason"] = "manual_exit";
  ASSERT_TRUE(PostWorkerEvent("attach-session-1", "session_shutdown",
                              shutdown_payload, &response));
  ASSERT_EQ(response.status, 200u);
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id, "done",
                               std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForSessionState(cookie, "machine-a", "attach-session-1",
                                  "ended", std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [task_id](const boost::json::object& event) {
        if (!HasStringField(event, "event_type", "task_completed")) {
          return false;
        }
        const boost::json::object* payload = EventPayload(event);
        const boost::json::value* id =
            payload != nullptr ? payload->if_contains("task_id") : nullptr;
        return id != nullptr && id->is_int64() && id->get_int64() == task_id;
      },
      std::chrono::seconds(5)));
  ASSERT_TRUE(PostWorkerAttach(worker_ingest_port_, rotated_code,
                               "attach-session-3", "pi", "reuse",
                               &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_attach_code");

  std::int64_t cancel_task = 0;
  std::string cancel_code;
  ASSERT_TRUE(CreateAttachTask(cookie, "Cancel attached task", "demo",
                               {"os:test"}, {"src/cancel.cc"}, &cancel_task,
                               &cancel_code));
  ASSERT_TRUE(PostWorkerAttach(worker_ingest_port_, cancel_code,
                               "cancel-session", "pi", "cancel", &response));
  ASSERT_EQ(response.status, 200u);
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", cancel_task,
                               "running", std::chrono::seconds(5)));
  ASSERT_TRUE(PostApi(cookie,
                      "/api/tasks/" + std::to_string(cancel_task) +
                          "/cancel",
                      "", &response));
  ASSERT_EQ(response.status, 200u);
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", cancel_task,
                               "cancelled", std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForSessionState(cookie, "machine-a", "cancel-session",
                                  "ended", std::chrono::seconds(5)));
}

TEST_F(HubBlackBoxTest, AttachModeFailsTaskOnWorkerDisconnect) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::milliseconds(5000), nullptr));

  std::int64_t task_id = 0;
  std::string attach_code;
  ASSERT_TRUE(CreateAttachTask(cookie, "Disconnect attach task", "demo",
                               {"os:test"}, {"src/main.cc"}, &task_id,
                               &attach_code));
  HttpResponse response;
  ASSERT_TRUE(PostWorkerAttach(worker_ingest_port_, attach_code,
                               "disconnect-session", "pi", "disc", &response));
  ASSERT_EQ(response.status, 200u);
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id,
                               "running", std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForEventMatching(
      cookie, "machine-a",
      [](const boost::json::object& event) {
        return HasStringField(event, "event_type", "lease_acquired");
      },
      std::chrono::seconds(5)));
  worker_process_.Stop(false);
  ASSERT_TRUE(WaitForItemState(cookie, "/api/tasks", "id", task_id, "failed",
                               std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForSessionState(cookie, "machine-a", "disconnect-session",
                                  "ended", std::chrono::seconds(5)));
  boost::json::value leases;
  ASSERT_TRUE(GetApiJson(cookie, "/api/leases", &leases));
  ASSERT_TRUE(leases.is_array());
  bool found_lease = false;
  for (const boost::json::value& item : leases.get_array()) {
    if (!item.is_object()) {
      continue;
    }
    const boost::json::object& lease = item.as_object();
    if (IntField(lease, "task_id") == task_id) {
      found_lease = true;
      EXPECT_EQ(StringField(lease, "state"), "released");
    }
  }
  EXPECT_TRUE(found_lease);
}

TEST_F(HubBlackBoxTest, AgentMessageProtocolValidationAndOnlinePush) {
  WsClient worker_a;
  ASSERT_TRUE(ConnectWorker(&worker_a, kWorkerTokenA));
  boost::json::object request;
  request["type"] = protocol::message_type::kAgentMessageSend;
  request["session_id"] = "session-a";
  request["target_machine_id"] = "machine-b";
  request["target_session_id"] = "session-b";
  request["body"] = "before hello";
  request["correlation_id"] = "before-hello";
  boost::json::object response;
  ASSERT_TRUE(
      RequestJson(&worker_a, protocol::SerializeJson(request), &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "not_registered");
  EXPECT_EQ(StringField(response, "correlation_id"), "before-hello");

  ASSERT_TRUE(worker_a.Send(MakeHello("machine-a")));
  std::string frame;
  ASSERT_TRUE(worker_a.Recv(&frame));
  ASSERT_EQ(StringField(ParseObject(frame), "type"), "welcome");

  request["correlation_id"] = "invalid-empty";
  request["body"] = "";
  ASSERT_TRUE(
      RequestJson(&worker_a, protocol::SerializeJson(request), &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "invalid_message");
  EXPECT_EQ(StringField(response, "correlation_id"), "invalid-empty");

  request["correlation_id"] = "invalid-target";
  request["body"] = "hello";
  request["target_machine_id"] = "../machine-b";
  ASSERT_TRUE(
      RequestJson(&worker_a, protocol::SerializeJson(request), &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "invalid_message");

  request["correlation_id"] = "unknown-target";
  request["target_machine_id"] = "machine-zzz";
  ASSERT_TRUE(
      RequestJson(&worker_a, protocol::SerializeJson(request), &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "machine_not_found");
  EXPECT_EQ(StringField(response, "correlation_id"), "unknown-target");

  WsClient worker_b;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_b, kWorkerTokenB,
                                       "machine-b"));
  request["target_machine_id"] = "machine-b";
  request["correlation_id"] = "online-1";
  ASSERT_TRUE(
      RequestJson(&worker_a, protocol::SerializeJson(request), &response));
  ASSERT_EQ(StringField(response, "type"), "agent_message_sent");
  EXPECT_EQ(StringField(response, "correlation_id"), "online-1");
  const boost::json::object sent = ObjectField(response, "message");
  const std::int64_t message_id = IntField(sent, "id");
  EXPECT_GT(message_id, 0);
  EXPECT_EQ(StringField(sent, "from_machine_id"), "machine-a");
  EXPECT_EQ(StringField(sent, "from_session_id"), "session-a");
  EXPECT_EQ(StringField(sent, "to_machine_id"), "machine-b");
  EXPECT_EQ(StringField(sent, "to_session_id"), "session-b");
  EXPECT_EQ(StringField(sent, "body"), "hello");
  EXPECT_EQ(StringField(sent, "state"), "queued");
  EXPECT_TRUE(sent.if_contains("delivered_at_ms") != nullptr);
  EXPECT_TRUE(sent.if_contains("delivered_at_ms")->is_null());

  ASSERT_TRUE(worker_b.Recv(&frame));
  const boost::json::object pushed = ParseObject(frame);
  EXPECT_EQ(StringField(pushed, "type"), "agent_message");
  auto parsed_message = protocol::ParseAgentMessageFrame(pushed);
  ASSERT_TRUE(parsed_message.ok()) << parsed_message.error();
  EXPECT_EQ(parsed_message.value().id, message_id);
  EXPECT_EQ(parsed_message.value().body, "hello");
  EXPECT_EQ(parsed_message.value().state, "queued");

  boost::json::object inbox_request;
  inbox_request["type"] = protocol::message_type::kAgentInboxFetch;
  inbox_request["session_id"] = "session-b";
  inbox_request["correlation_id"] = "inbox-queued";
  ASSERT_TRUE(RequestJson(&worker_b, protocol::SerializeJson(inbox_request),
                          &response));
  EXPECT_EQ(StringField(response, "type"), "agent_inbox");
  EXPECT_EQ(StringField(response, "correlation_id"), "inbox-queued");
  EXPECT_EQ(StringField(response, "session_id"), "session-b");
  EXPECT_TRUE(ArrayField(response, "messages").empty());

  boost::json::object consume_request;
  consume_request["type"] = protocol::message_type::kAgentMessageConsume;
  consume_request["session_id"] = "session-b";
  consume_request["message_id"] = message_id;
  consume_request["correlation_id"] = "consume-queued";
  ASSERT_TRUE(RequestJson(&worker_b, protocol::SerializeJson(consume_request),
                          &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "invalid_state");
  EXPECT_EQ(StringField(response, "correlation_id"), "consume-queued");

  boost::json::object malformed_fetch;
  malformed_fetch["type"] = protocol::message_type::kAgentInboxFetch;
  malformed_fetch["correlation_id"] = "inbox-malformed";
  ASSERT_TRUE(RequestJson(&worker_b, protocol::SerializeJson(malformed_fetch),
                          &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "invalid_message");

  boost::json::object malformed_consume;
  malformed_consume["type"] = protocol::message_type::kAgentMessageConsume;
  malformed_consume["session_id"] = "session-b";
  malformed_consume["message_id"] = 0;
  ASSERT_TRUE(
      RequestJson(&worker_b, protocol::SerializeJson(malformed_consume),
                  &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "invalid_message");

  boost::json::object delivery_payload;
  delivery_payload["message_id"] = message_id;
  ASSERT_TRUE(worker_b.Send(MakeEventFrame("session-b", 1,
                                           "agent_message",
                                           delivery_payload)));
  ASSERT_TRUE(worker_b.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "cursor_ack");

  inbox_request["correlation_id"] = "inbox-delivered";
  ASSERT_TRUE(RequestJson(&worker_b, protocol::SerializeJson(inbox_request),
                          &response));
  EXPECT_EQ(StringField(response, "type"), "agent_inbox");
  EXPECT_EQ(StringField(response, "correlation_id"), "inbox-delivered");
  boost::json::array inbox_messages = ArrayField(response, "messages");
  ASSERT_EQ(inbox_messages.size(), 1u);
  ASSERT_TRUE(inbox_messages[0].is_object());
  const boost::json::object& inbox_message = inbox_messages[0].as_object();
  EXPECT_EQ(IntField(inbox_message, "id"), message_id);
  EXPECT_EQ(StringField(inbox_message, "state"), "delivered");
  EXPECT_GT(IntField(inbox_message, "delivered_at_ms"), 0);
  EXPECT_TRUE(inbox_message.if_contains("consumed_at_ms") != nullptr);
  EXPECT_TRUE(inbox_message.if_contains("consumed_at_ms")->is_null());

  consume_request["session_id"] = "other-session";
  consume_request["correlation_id"] = "consume-wrong-session";
  ASSERT_TRUE(RequestJson(&worker_b, protocol::SerializeJson(consume_request),
                          &response));
  EXPECT_EQ(StringField(response, "type"), "error");
  EXPECT_EQ(StringField(response, "code"), "message_not_found");

  consume_request["session_id"] = "session-b";
  consume_request["correlation_id"] = "consume-1";
  ASSERT_TRUE(RequestJson(&worker_b, protocol::SerializeJson(consume_request),
                          &response));
  ASSERT_EQ(StringField(response, "type"), "agent_message_consumed");
  EXPECT_EQ(StringField(response, "correlation_id"), "consume-1");
  const boost::json::object consumed = ObjectField(response, "message");
  EXPECT_EQ(IntField(consumed, "id"), message_id);
  EXPECT_EQ(StringField(consumed, "state"), "consumed");
  const std::int64_t consumed_at_ms = IntField(consumed, "consumed_at_ms");
  EXPECT_GT(consumed_at_ms, 0);

  consume_request["correlation_id"] = "consume-2";
  ASSERT_TRUE(RequestJson(&worker_b, protocol::SerializeJson(consume_request),
                          &response));
  ASSERT_EQ(StringField(response, "type"), "agent_message_consumed");
  EXPECT_EQ(StringField(response, "correlation_id"), "consume-2");
  EXPECT_EQ(IntField(ObjectField(response, "message"), "consumed_at_ms"),
            consumed_at_ms);

  inbox_request["correlation_id"] = "inbox-consumed";
  ASSERT_TRUE(RequestJson(&worker_b, protocol::SerializeJson(inbox_request),
                          &response));
  EXPECT_EQ(StringField(response, "type"), "agent_inbox");
  EXPECT_TRUE(ArrayField(response, "messages").empty());
}

TEST_F(HubBlackBoxTest, AgentMessageQueuesAndDeliversThroughWorkerIngest) {
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  // Register machine-b once so the target machine exists, then disconnect so
  // the message is queued for reconnect delivery.
  {
    WsClient worker_b;
    ASSERT_TRUE(ConnectAndRegisterWorker(&worker_b, kWorkerTokenB,
                                         "machine-b"));
    worker_b.Close();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(80));

  HttpResponse response;
  ASSERT_TRUE(HttpRequest(
      worker_ingest_port_, "POST", "/messages", "{}",
      {{"Content-Type", "application/json"}}, &response));
  EXPECT_EQ(response.status, 401u);
  ASSERT_TRUE(HttpRequest(
      worker_ingest_port_, "GET", "/messages", "",
      {{"Authorization", std::string("Bearer ") + kIngestToken}},
      &response));
  EXPECT_EQ(response.status, 405u);
  ASSERT_TRUE(HttpRequest(
      worker_ingest_port_, "POST", "/messages", "not json",
      {{"Authorization", std::string("Bearer ") + kIngestToken},
       {"Content-Type", "application/json"}},
      &response));
  EXPECT_EQ(response.status, 400u);
  ASSERT_TRUE(PostWorkerMessage(worker_ingest_port_, "sender-session",
                                "machine-b", "target-session", "",
                                &response));
  EXPECT_EQ(response.status, 400u);
  ASSERT_TRUE(PostWorkerMessage(
      worker_ingest_port_, "sender-session", "machine-b", "target-session",
      std::string(protocol::kMaxAgentMessageBodyBytes + 1, 'x'), &response));
  EXPECT_EQ(response.status, 400u);
  ASSERT_TRUE(PostWorkerMessage(worker_ingest_port_, "sender-session",
                                "machine-zzz", "target-session", "hello",
                                &response));
  EXPECT_EQ(response.status, 404u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "machine_not_found");

  WsClient ui;
  ASSERT_TRUE(ConnectUi(&ui, cookie));
  ASSERT_TRUE(PostWorkerMessage(worker_ingest_port_, "sender-session",
                                "machine-b", "target-session",
                                "hello target", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object sent_envelope = ParseObject(response.body);
  EXPECT_TRUE(BoolField(sent_envelope, "ok"));
  const boost::json::object sent = ObjectField(sent_envelope, "message");
  const std::int64_t message_id = IntField(sent, "id");
  ASSERT_GT(message_id, 0);
  EXPECT_EQ(StringField(sent, "from_machine_id"), "machine-a");
  EXPECT_EQ(StringField(sent, "from_session_id"), "sender-session");
  EXPECT_EQ(StringField(sent, "to_machine_id"), "machine-b");
  EXPECT_EQ(StringField(sent, "to_session_id"), "target-session");
  EXPECT_EQ(StringField(sent, "body"), "hello target");
  EXPECT_EQ(StringField(sent, "state"), "queued");
  EXPECT_GT(IntField(sent, "created_at_ms"), 0);
  EXPECT_TRUE(sent.if_contains("delivered_at_ms") != nullptr);
  EXPECT_TRUE(sent.if_contains("delivered_at_ms")->is_null());
  boost::json::object queued_message;
  ASSERT_TRUE(WaitForMessageState(cookie, message_id, "queued",
                                  std::chrono::seconds(2),
                                  &queued_message));
  EXPECT_EQ(StringField(queued_message, "body"), "hello target");

  boost::json::object queued_notice;
  ASSERT_TRUE(RecvNotificationOfType(&ui, "agent_message", &queued_notice))
      << ReadFileOrEmpty(log_path_);
  EXPECT_EQ(IntField(queued_notice, "message_id"), message_id);

  WsClient worker_b;
  ASSERT_TRUE(ConnectAndRegisterWorker(&worker_b, kWorkerTokenB,
                                       "machine-b"));
  std::string frame;
  bool received_pending = false;
  boost::json::object pushed;
  for (int attempt = 0; attempt < 4; ++attempt) {
    ASSERT_TRUE(worker_b.Recv(&frame));
    boost::json::object object = ParseObject(frame);
    if (StringField(object, "type") == "agent_message") {
      pushed = std::move(object);
      received_pending = true;
      break;
    }
  }
  ASSERT_TRUE(received_pending);
  auto pending_message = protocol::ParseAgentMessageFrame(pushed);
  ASSERT_TRUE(pending_message.ok()) << pending_message.error();
  EXPECT_EQ(pending_message.value().id, message_id);
  EXPECT_EQ(pending_message.value().from_session_id, "sender-session");
  EXPECT_EQ(pending_message.value().to_session_id, "target-session");
  EXPECT_EQ(pending_message.value().body, "hello target");

  boost::json::object event_payload;
  event_payload["message_id"] = message_id;
  event_payload["from_machine_id"] = "machine-a";
  event_payload["from_session_id"] = "sender-session";
  event_payload["body"] = "hello target";
  event_payload["created_at_ms"] = pending_message.value().created_at_ms;
  ASSERT_TRUE(worker_b.Send(MakeEventFrame("target-session", 1,
                                           "agent_message",
                                           event_payload)));
  ASSERT_TRUE(worker_b.Recv(&frame));
  EXPECT_EQ(StringField(ParseObject(frame), "type"), "cursor_ack");

  boost::json::object delivered_message;
  ASSERT_TRUE(WaitForMessageState(cookie, message_id, "delivered",
                                  std::chrono::seconds(5),
                                  &delivered_message));
  EXPECT_GT(IntField(delivered_message, "delivered_at_ms"), 0);
  EXPECT_EQ(StringField(delivered_message, "body"), "hello target");
  boost::json::object delivered_notice;
  ASSERT_TRUE(RecvNotificationOfType(&ui, "agent_message", &delivered_notice))
      << ReadFileOrEmpty(log_path_);
  EXPECT_EQ(IntField(delivered_notice, "message_id"), message_id);

  boost::json::array events;
  ASSERT_TRUE(WaitForEvents(cookie, "machine-b", "target-session", 1,
                            std::chrono::seconds(2), &events));
  ASSERT_EQ(events.size(), 1u);
  ASSERT_TRUE(events[0].is_object());
  const boost::json::object& delivered_event = events[0].as_object();
  EXPECT_EQ(StringField(delivered_event, "event_type"), "agent_message");
  EXPECT_EQ(IntField(ObjectField(delivered_event, "payload"), "message_id"),
            message_id);

  boost::json::value sessions_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/sessions", &sessions_value));
  ASSERT_TRUE(sessions_value.is_array());
  bool found_sender_session = false;
  bool found_target_session = false;
  for (const boost::json::value& item : sessions_value.get_array()) {
    if (!item.is_object()) {
      continue;
    }
    const boost::json::object& session = item.as_object();
    if (StringFieldOrEmpty(session, "machine_id") == "machine-a" &&
        StringFieldOrEmpty(session, "session_id") == "sender-session") {
      found_sender_session = true;
    }
    if (StringFieldOrEmpty(session, "machine_id") == "machine-b" &&
        StringFieldOrEmpty(session, "session_id") == "target-session") {
      found_target_session = true;
    }
  }
  EXPECT_TRUE(found_sender_session);
  EXPECT_TRUE(found_target_session);

  // While machine-b stays online, a second message is pushed immediately.
  ASSERT_TRUE(PostWorkerMessage(worker_ingest_port_, "sender-session",
                                "machine-b", "target-session",
                                "second message", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const std::int64_t second_id =
      IntField(ObjectField(ParseObject(response.body), "message"), "id");
  ASSERT_GT(second_id, message_id);
  ASSERT_TRUE(worker_b.Recv(&frame));
  auto second_pushed = protocol::ParseAgentMessageFrame(ParseObject(frame));
  ASSERT_TRUE(second_pushed.ok()) << second_pushed.error();
  EXPECT_EQ(second_pushed.value().id, second_id);
  EXPECT_EQ(second_pushed.value().body, "second message");
  boost::json::object second_payload;
  second_payload["message_id"] = second_id;
  ASSERT_TRUE(worker_b.Send(MakeEventFrame("target-session", 2,
                                           "agent_message",
                                           second_payload)));
  ASSERT_TRUE(worker_b.Recv(&frame));
  EXPECT_TRUE(WaitForMessageState(cookie, second_id, "delivered",
                                  std::chrono::seconds(5)));
}

TEST_F(HubBlackBoxTest, OperatorMessagesQueuePushDeliverAndConsume) {
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  WsClient ui;
  ASSERT_TRUE(ConnectUi(&ui, cookie));

  boost::json::object valid_body;
  valid_body["target_machine_id"] = "machine-a";
  valid_body["target_session_id"] = "operator-session";
  valid_body["body"] = "hello from operator";

  HttpResponse response;
  ASSERT_TRUE(HttpRequest(port_, "POST", "/api/messages",
                          protocol::SerializeJson(valid_body),
                          {{"Content-Type", "application/json"}}, &response));
  EXPECT_EQ(response.status, 401u);

  ASSERT_TRUE(PostApi(cookie, "/api/messages", "{", &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_json");

  auto post_operator = [&](const boost::json::object& body) {
    return PostApi(cookie, "/api/messages", protocol::SerializeJson(body),
                   &response);
  };

  boost::json::object missing_body = valid_body;
  missing_body.erase("body");
  ASSERT_TRUE(post_operator(missing_body));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_request");

  boost::json::object empty_session = valid_body;
  empty_session["target_session_id"] = "";
  ASSERT_TRUE(post_operator(empty_session));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_request");

  boost::json::object invalid_machine = valid_body;
  invalid_machine["target_machine_id"] = "../bad";
  ASSERT_TRUE(post_operator(invalid_machine));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_request");

  boost::json::object oversized = valid_body;
  oversized["body"] =
      std::string(protocol::kMaxAgentMessageBodyBytes + 1, 'x');
  ASSERT_TRUE(post_operator(oversized));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_request");

  boost::json::object unknown_machine = valid_body;
  unknown_machine["target_machine_id"] = "machine-zzz";
  ASSERT_TRUE(post_operator(unknown_machine));
  EXPECT_EQ(response.status, 404u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "machine_not_found");

  ASSERT_TRUE(post_operator(valid_body));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object envelope = ParseObject(response.body);
  EXPECT_TRUE(BoolField(envelope, "ok"));
  const boost::json::object sent = ObjectField(envelope, "message");
  const std::int64_t message_id = IntField(sent, "id");
  ASSERT_GT(message_id, 0);
  EXPECT_EQ(StringField(sent, "from_machine_id"), "hub");
  EXPECT_EQ(StringField(sent, "from_session_id"), "operator");
  EXPECT_EQ(StringField(sent, "to_machine_id"), "machine-a");
  EXPECT_EQ(StringField(sent, "to_session_id"), "operator-session");
  EXPECT_EQ(StringField(sent, "body"), "hello from operator");
  EXPECT_EQ(StringField(sent, "state"), "queued");
  EXPECT_GT(IntField(sent, "created_at_ms"), 0);
  EXPECT_TRUE(sent.if_contains("delivered_at_ms") != nullptr);
  EXPECT_TRUE(sent.if_contains("delivered_at_ms")->is_null());

  boost::json::object queued_notice;
  ASSERT_TRUE(RecvNotificationOfType(&ui, "agent_message", &queued_notice))
      << ReadFileOrEmpty(log_path_);
  EXPECT_EQ(IntField(queued_notice, "message_id"), message_id);

  boost::json::object delivered;
  ASSERT_TRUE(WaitForMessageState(cookie, message_id, "delivered",
                                  std::chrono::seconds(5), &delivered));
  EXPECT_GT(IntField(delivered, "delivered_at_ms"), 0);
  EXPECT_EQ(StringField(delivered, "from_machine_id"), "hub");
  EXPECT_EQ(StringField(delivered, "from_session_id"), "operator");
  EXPECT_EQ(StringField(delivered, "body"), "hello from operator");

  boost::json::array events;
  ASSERT_TRUE(WaitForEvents(cookie, "machine-a", "operator-session", 1,
                            std::chrono::seconds(5), &events));
  ASSERT_EQ(events.size(), 1u);
  ASSERT_TRUE(events[0].is_object());
  const boost::json::object& delivered_event = events[0].as_object();
  EXPECT_EQ(StringField(delivered_event, "event_type"), "agent_message");
  const boost::json::object& event_payload =
      ObjectField(delivered_event, "payload");
  EXPECT_EQ(IntField(event_payload, "message_id"), message_id);
  EXPECT_EQ(StringField(event_payload, "from_machine_id"), "hub");
  EXPECT_EQ(StringField(event_payload, "from_session_id"), "operator");

  const auto auth = std::string("Bearer ") + kIngestToken;
  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "GET",
                          "/inbox?session_id=operator-session", "",
                          {{"Authorization", auth}}, &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::array inbox =
      ArrayField(ParseObject(response.body), "messages");
  ASSERT_EQ(inbox.size(), 1u);
  ASSERT_TRUE(inbox[0].is_object());
  const boost::json::object& inbox_message = inbox[0].as_object();
  EXPECT_EQ(IntField(inbox_message, "id"), message_id);
  EXPECT_EQ(StringField(inbox_message, "from_machine_id"), "hub");
  EXPECT_EQ(StringField(inbox_message, "from_session_id"), "operator");
  EXPECT_EQ(StringField(inbox_message, "body"), "hello from operator");

  boost::json::object ack_body;
  ack_body["session_id"] = "operator-session";
  ack_body["message_id"] = message_id;
  ASSERT_TRUE(HttpRequest(
      worker_ingest_port_, "POST", "/inbox/ack",
      protocol::SerializeJson(ack_body),
      {{"Authorization", auth}, {"Content-Type", "application/json"}},
      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object acked = ParseObject(response.body);
  EXPECT_TRUE(BoolField(acked, "ok"));
  EXPECT_EQ(StringField(ObjectField(acked, "message"), "state"),
            "consumed");

  boost::json::object consumed_snapshot;
  ASSERT_TRUE(WaitForMessageState(cookie, message_id, "consumed",
                                  std::chrono::seconds(2),
                                  &consumed_snapshot));
  EXPECT_GT(IntField(consumed_snapshot, "consumed_at_ms"), 0);

  boost::json::value sessions_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/sessions", &sessions_value));
  ASSERT_TRUE(sessions_value.is_array());
  bool found_target_session = false;
  bool found_operator_session = false;
  for (const boost::json::value& item : sessions_value.get_array()) {
    if (!item.is_object()) {
      continue;
    }
    const boost::json::object& session = item.as_object();
    if (StringFieldOrEmpty(session, "machine_id") == "machine-a" &&
        StringFieldOrEmpty(session, "session_id") == "operator-session") {
      found_target_session = true;
    }
    if (StringFieldOrEmpty(session, "machine_id") == "hub") {
      found_operator_session = true;
    }
  }
  EXPECT_TRUE(found_target_session);
  EXPECT_FALSE(found_operator_session);

  boost::json::value machines_value;
  ASSERT_TRUE(GetApiJson(cookie, "/api/machines", &machines_value));
  ASSERT_TRUE(machines_value.is_array());
  for (const boost::json::value& item : machines_value.get_array()) {
    if (item.is_object()) {
      EXPECT_NE(StringFieldOrEmpty(item.as_object(), "machine_id"), "hub");
    }
  }
}

TEST_F(HubBlackBoxTest, AgentInboxLoopbackFetchAndConsume) {
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)))
      << ReadFileOrEmpty(worker_log_path_);
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  WsClient ui;
  ASSERT_TRUE(ConnectUi(&ui, cookie));

  HttpResponse response;
  ASSERT_TRUE(PostWorkerMessage(worker_ingest_port_, "sender-session",
                                "machine-a", "inbox-session",
                                "hello inbox", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const std::int64_t message_id =
      IntField(ObjectField(ParseObject(response.body), "message"), "id");
  ASSERT_GT(message_id, 0);
  ASSERT_TRUE(WaitForMessageState(cookie, message_id, "delivered",
                                  std::chrono::seconds(5)));

  const auto auth = std::string("Bearer ") + kIngestToken;
  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "GET",
                          "/inbox?session_id=inbox-session", "", {}, &response));
  EXPECT_EQ(response.status, 401u);
  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "POST",
                          "/inbox?session_id=inbox-session", "",
                          {{"Authorization", auth}}, &response));
  EXPECT_EQ(response.status, 405u);
  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "GET", "/inbox", "",
                          {{"Authorization", auth}}, &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_request");
  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "GET",
                          "/inbox?session_id=inbox-session", "",
                          {{"Authorization", auth}}, &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object inbox = ParseObject(response.body);
  EXPECT_TRUE(BoolField(inbox, "ok"));
  EXPECT_EQ(StringField(inbox, "session_id"), "inbox-session");
  const boost::json::array inbox_messages = ArrayField(inbox, "messages");
  ASSERT_EQ(inbox_messages.size(), 1u);
  ASSERT_TRUE(inbox_messages[0].is_object());
  const boost::json::object& inbox_message = inbox_messages[0].as_object();
  EXPECT_EQ(IntField(inbox_message, "id"), message_id);
  EXPECT_EQ(StringField(inbox_message, "state"), "delivered");
  EXPECT_EQ(StringField(inbox_message, "body"), "hello inbox");
  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "GET",
                          "/inbox?session_id=other-session", "",
                          {{"Authorization", auth}}, &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_TRUE(ArrayField(ParseObject(response.body), "messages").empty());

  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "POST", "/inbox/ack",
                          "", {}, &response));
  EXPECT_EQ(response.status, 401u);
  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "GET", "/inbox/ack", "",
                          {{"Authorization", auth}}, &response));
  EXPECT_EQ(response.status, 405u);
  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "POST", "/inbox/ack",
                          "not json",
                          {{"Authorization", auth},
                           {"Content-Type", "application/json"}},
                          &response));
  EXPECT_EQ(response.status, 400u);

  boost::json::object ack_body;
  ack_body["session_id"] = "other-session";
  ack_body["message_id"] = message_id;
  ASSERT_TRUE(HttpRequest(
      worker_ingest_port_, "POST", "/inbox/ack",
      protocol::SerializeJson(ack_body),
      {{"Authorization", auth}, {"Content-Type", "application/json"}},
      &response));
  EXPECT_EQ(response.status, 404u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "message_not_found");

  ack_body["session_id"] = "inbox-session";
  ASSERT_TRUE(HttpRequest(
      worker_ingest_port_, "POST", "/inbox/ack",
      protocol::SerializeJson(ack_body),
      {{"Authorization", auth}, {"Content-Type", "application/json"}},
      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object acked = ParseObject(response.body);
  EXPECT_TRUE(BoolField(acked, "ok"));
  const boost::json::object consumed_message =
      ObjectField(acked, "message");
  EXPECT_EQ(IntField(consumed_message, "id"), message_id);
  EXPECT_EQ(StringField(consumed_message, "state"), "consumed");
  const std::int64_t consumed_at_ms =
      IntField(consumed_message, "consumed_at_ms");
  EXPECT_GT(consumed_at_ms, 0);

  ASSERT_TRUE(HttpRequest(
      worker_ingest_port_, "POST", "/inbox/ack",
      protocol::SerializeJson(ack_body),
      {{"Authorization", auth}, {"Content-Type", "application/json"}},
      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(IntField(ObjectField(ParseObject(response.body), "message"),
                     "consumed_at_ms"),
            consumed_at_ms);

  ASSERT_TRUE(HttpRequest(worker_ingest_port_, "GET",
                          "/inbox?session_id=inbox-session", "",
                          {{"Authorization", auth}}, &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_TRUE(ArrayField(ParseObject(response.body), "messages").empty());
  boost::json::object consumed_snapshot;
  ASSERT_TRUE(WaitForMessageState(cookie, message_id, "consumed",
                                  std::chrono::seconds(2),
                                  &consumed_snapshot));
  EXPECT_EQ(IntField(consumed_snapshot, "consumed_at_ms"), consumed_at_ms);
  boost::json::object consumed_notice;
  ASSERT_TRUE(RecvNotificationOfType(&ui, "agent_message", &consumed_notice))
      << ReadFileOrEmpty(log_path_);
  EXPECT_EQ(IntField(consumed_notice, "message_id"), message_id);
}

TEST_F(HubBlackBoxTest, ManagedSessionScratchSuccessTurnAndPagination) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker("success"));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));

  boost::json::value machines;
  ASSERT_TRUE(GetApiJson(cookie, "/api/machines", &machines));
  ASSERT_TRUE(machines.is_array());
  ASSERT_FALSE(machines.get_array().empty());
  const boost::json::object machine = machines.get_array()[0].as_object();
  const boost::json::value* runtimes = machine.if_contains("runtimes");
  ASSERT_NE(runtimes, nullptr);
  ASSERT_TRUE(runtimes->is_array());
  bool found_runtime = false;
  for (const boost::json::value& runtime_value : runtimes->get_array()) {
    ASSERT_TRUE(runtime_value.is_object());
    const boost::json::object& runtime = runtime_value.as_object();
    if (StringFieldOrEmpty(runtime, "name") == "fake" &&
        BoolField(runtime, "available")) {
      found_runtime = true;
      EXPECT_EQ(IntField(runtime, "protocol_version"), 1);
      EXPECT_EQ(StringField(runtime, "adapter"), "acp-managed");
      const boost::json::object runtime_capabilities =
          ObjectField(runtime, "capabilities");
      EXPECT_TRUE(BoolField(runtime_capabilities, "can_prompt"));
      EXPECT_TRUE(BoolField(runtime_capabilities, "workspace_files"));
      EXPECT_FALSE(BoolField(runtime_capabilities, "inbox_messages"));
      EXPECT_TRUE(BoolField(runtime_capabilities, "resume_history"));
    }
  }
  EXPECT_TRUE(found_runtime);

  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie, "/api/managed-sessions",
                      R"({"machine_id":"machine-a","workspace_kind":"scratch","runtime":"fake"})",
                      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object created = ParseObject(response.body);
  boost::json::object session = ObjectField(created, "session");
  const std::string session_id = StringField(session, "session_id");
  ASSERT_FALSE(session_id.empty());
  EXPECT_EQ(StringField(session, "state"), "idle");
  EXPECT_EQ(StringField(session, "runtime"), "fake");
  EXPECT_EQ(IntField(session, "runtime_protocol_version"), 1);
  EXPECT_EQ(StringField(session, "adapter"), "acp-managed");
  const boost::json::object session_capabilities =
      ObjectField(session, "capabilities");
  EXPECT_TRUE(BoolField(session_capabilities, "can_prompt"));
  EXPECT_TRUE(BoolField(session_capabilities, "can_cancel"));
  EXPECT_TRUE(BoolField(session_capabilities, "can_close"));
  EXPECT_TRUE(BoolField(session_capabilities, "streaming_items"));
  EXPECT_TRUE(BoolField(session_capabilities, "permission_gates"));
  EXPECT_TRUE(BoolField(session_capabilities, "workspace_remove"));
  EXPECT_FALSE(BoolField(session_capabilities, "inbox_messages"));
  EXPECT_TRUE(BoolField(session_capabilities, "resume_history"));
  EXPECT_EQ(StringField(session, "agent_name"), "fake-acp-agent");
  EXPECT_EQ(StringField(session, "agent_version"), "0.0.1");
  const boost::json::object workspace = ObjectField(session, "workspace");
  EXPECT_EQ(StringField(workspace, "kind"), "scratch");
  EXPECT_EQ(StringField(workspace, "state"), "ready");
  EXPECT_EQ(StringField(workspace, "repo"), "");

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"ping"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object prompt_accepted = ParseObject(response.body);
  EXPECT_EQ(StringField(prompt_accepted, "session_id"), session_id);
  EXPECT_EQ(StringField(prompt_accepted, "turn_id"), "turn-1");

  boost::json::object idle_session;
  ASSERT_TRUE(WaitForSessionIdleAndItems(cookie, session_id, 6,
                                         std::chrono::seconds(10),
                                         &idle_session))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(IntField(idle_session, "last_item_seq"), 6);
  const boost::json::value* turns_value = idle_session.if_contains("turns");
  ASSERT_NE(turns_value, nullptr);
  ASSERT_TRUE(turns_value->is_array());
  ASSERT_EQ(turns_value->get_array().size(), 1u);
  const boost::json::object turn = turns_value->get_array()[0].as_object();
  EXPECT_EQ(StringField(turn, "turn_id"), "turn-1");
  EXPECT_EQ(StringField(turn, "state"), "completed");
  EXPECT_EQ(StringField(turn, "stop_reason"), "end_turn");

  std::vector<std::string> kinds;
  std::int64_t last_seq = 0;
  for (int page_index = 0; page_index < 3; ++page_index) {
    boost::json::object page;
    ASSERT_TRUE(GetSessionItems(cookie, session_id, last_seq, 2, &page));
    const boost::json::value* items_value = page.if_contains("items");
    ASSERT_NE(items_value, nullptr);
    ASSERT_TRUE(items_value->is_array());
    const boost::json::array& items = items_value->get_array();
    if (page_index < 2) {
      EXPECT_TRUE(BoolField(page, "has_more"));
      EXPECT_EQ(items.size(), 2u);
    } else {
      EXPECT_FALSE(BoolField(page, "has_more"));
      EXPECT_EQ(items.size(), 2u);
    }
    for (const boost::json::value& item_value : items) {
      ASSERT_TRUE(item_value.is_object());
      const boost::json::object& item = item_value.as_object();
      const std::int64_t seq = IntField(item, "item_seq");
      EXPECT_GT(seq, last_seq);
      last_seq = seq;
      kinds.push_back(StringField(item, "kind"));
      if (kinds.back() == "agent_message") {
        const boost::json::object payload = ObjectField(item, "payload");
        EXPECT_EQ(StringField(payload, "text"), "FAKE_ACP_OK");
        EXPECT_TRUE(BoolField(item, "completed"));
      }
      if (kinds.back() == "tool_call") {
        const boost::json::object payload = ObjectField(item, "payload");
        EXPECT_EQ(StringField(payload, "toolCallId"), "call-1");
        EXPECT_EQ(StringField(payload, "status"), "completed");
        EXPECT_TRUE(BoolField(item, "completed"));
      }
    }
    EXPECT_EQ(IntField(page, "next_cursor"), last_seq);
  }
  EXPECT_EQ(kinds.size(), 6u);
  EXPECT_EQ(kinds[0], "user_message");
  EXPECT_EQ(kinds[1], "agent_thought");
  EXPECT_EQ(kinds[2], "tool_call");
  EXPECT_EQ(kinds[3], "agent_message");
  EXPECT_EQ(kinds[4], "usage");
  EXPECT_EQ(kinds[5], "turn_end");

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/close",
                      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object closed_body = ParseObject(response.body);
  const boost::json::object closed_session =
      ObjectField(closed_body, "session");
  EXPECT_EQ(StringField(closed_session, "state"), "closed");
  const boost::json::value* closed_at = closed_session.if_contains("closed_at_ms");
  ASSERT_NE(closed_at, nullptr);
  EXPECT_TRUE(closed_at->is_int64());
  EXPECT_GT(closed_at->get_int64(), 0);

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"late"})", &response));
  EXPECT_EQ(response.status, 409u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_state");
}

TEST_F(HubBlackBoxTest, ResumePiWebHistorySession) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker("success"));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));

  auto resume_body = [](const std::string& history_id) {
    boost::json::object body;
    body["machine_id"] = "machine-a";
    body["workspace_kind"] = "scratch";
    body["runtime"] = "fake";
    body["resume_history_session_id"] = history_id;
    return protocol::SerializeJson(body);
  };

  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie, "/api/managed-sessions",
                      resume_body("../escape"), &response));
  EXPECT_EQ(response.status, 400u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_request");
  ASSERT_TRUE(PostApi(
      cookie, "/api/managed-sessions",
      R"({"machine_id":"machine-a","workspace_kind":"scratch","runtime":"fake","resume_history_session_id":7})",
      &response));
  EXPECT_EQ(response.status, 400u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_request");

  ASSERT_TRUE(PostApi(cookie, "/api/managed-sessions",
                      resume_body("history-1"), &response))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object created = ParseObject(response.body);
  const boost::json::object session = ObjectField(created, "session");
  const std::string session_id = StringField(session, "session_id");
  ASSERT_FALSE(session_id.empty());
  EXPECT_EQ(StringField(session, "state"), "idle");
  EXPECT_EQ(StringField(session, "resume_history_session_id"), "history-1");
  const boost::json::object capabilities =
      ObjectField(session, "capabilities");
  EXPECT_TRUE(BoolField(capabilities, "resume_history"));
  EXPECT_FALSE(BoolField(capabilities, "inbox_messages"));

  boost::json::value managed_list;
  ASSERT_TRUE(GetApiJson(cookie, "/api/managed-sessions", &managed_list));
  ASSERT_TRUE(managed_list.is_array());
  bool list_has_resumed = false;
  for (const boost::json::value& item : managed_list.get_array()) {
    if (!item.is_object()) {
      continue;
    }
    const boost::json::object& object = item.as_object();
    if (StringFieldOrEmpty(object, "session_id") == session_id) {
      list_has_resumed = true;
      EXPECT_EQ(StringFieldOrEmpty(object, "resume_history_session_id"),
                "history-1");
    }
  }
  EXPECT_TRUE(list_has_resumed);

  // A history session can only back one active managed session at a time.
  ASSERT_TRUE(PostApi(cookie, "/api/managed-sessions",
                      resume_body("history-1"), &response));
  EXPECT_EQ(response.status, 409u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "history_session_active");

  // Active observed sessions also reject takeover until they end.
  boost::json::object start_payload;
  start_payload["runtime"] = "pi";
  start_payload["label"] = "Pi Web live";
  ASSERT_TRUE(PostWorkerEvent("history-observed", "session_start",
                              boost::json::value(start_payload),
                              &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForSessionState(cookie, "machine-a", "history-observed",
                                  "active", std::chrono::seconds(5), nullptr))
      << ReadFileOrEmpty(log_path_);
  ASSERT_TRUE(PostApi(cookie, "/api/managed-sessions",
                      resume_body("history-observed"), &response));
  EXPECT_EQ(response.status, 409u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "history_session_active");

  // The resumed session remains interactive and does not persist replayed
  // history chunks as new hub conversation items.
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"continue resumed work"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForSessionIdleAndItems(cookie, session_id, 6,
                                         std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  boost::json::object page;
  ASSERT_TRUE(GetSessionItems(cookie, session_id, 0, 200, &page));
  const std::string serialized = protocol::SerializeJson(page);
  EXPECT_NE(serialized.find("continue resumed work"), std::string::npos);
  EXPECT_NE(serialized.find("FAKE_ACP_OK"), std::string::npos);
  EXPECT_EQ(serialized.find("FAKE_HISTORY_REPLAY"), std::string::npos);
  EXPECT_EQ(serialized.find("FAKE_HISTORY_USER"), std::string::npos);

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/close", "{}",
                      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForManagedSessionState(cookie, session_id, "closed",
                                         std::chrono::seconds(5)));

  ASSERT_TRUE(PostApi(cookie, "/api/managed-sessions",
                      resume_body("history-missing"), &response));
  EXPECT_EQ(response.status, 404u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "history_not_found");
}

TEST_F(HubBlackBoxTest, ResumeHistoryRequiresRuntimeLoadSupport) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker(
      "success",
      {"--acp-runtime", "noload=" + agent_hub::tests::g_node_bin,
       "--acp-runtime-arg",
       "noload=" + agent_hub::tests::g_fake_acp_agent,
       "--acp-runtime-arg", "noload=--no-load-session"}));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));

  boost::json::value machines;
  ASSERT_TRUE(GetApiJson(cookie, "/api/machines", &machines));
  ASSERT_TRUE(machines.is_array());
  bool found_noload = false;
  for (const boost::json::value& machine_value : machines.get_array()) {
    if (!machine_value.is_object()) {
      continue;
    }
    const boost::json::value* runtimes =
        machine_value.as_object().if_contains("runtimes");
    if (runtimes == nullptr || !runtimes->is_array()) {
      continue;
    }
    for (const boost::json::value& runtime_value : runtimes->get_array()) {
      if (!runtime_value.is_object()) {
        continue;
      }
      const boost::json::object& runtime = runtime_value.as_object();
      if (StringFieldOrEmpty(runtime, "name") == "noload") {
        found_noload = true;
        EXPECT_EQ(StringField(runtime, "adapter"), "acp-managed");
        EXPECT_TRUE(BoolField(ObjectField(runtime, "capabilities"),
                              "resume_history"));
      }
    }
  }
  EXPECT_TRUE(found_noload);

  HttpResponse response;
  boost::json::object body;
  body["machine_id"] = "machine-a";
  body["workspace_kind"] = "scratch";
  body["runtime"] = "noload";
  body["resume_history_session_id"] = "history-1";
  ASSERT_TRUE(PostApi(cookie, "/api/managed-sessions",
                      protocol::SerializeJson(body), &response));
  EXPECT_EQ(response.status, 409u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "capability_not_supported");

  // A rejected resume must leave the runtime usable for normal new sessions.
  body.erase("resume_history_session_id");
  ASSERT_TRUE(PostApi(cookie, "/api/managed-sessions",
                      protocol::SerializeJson(body), &response))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(response.status, 200u) << response.body;
}

TEST_F(HubBlackBoxTest, ManagedSessionValidationAndDescriptorChecks) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());

  WsClient fake_worker;
  ASSERT_TRUE(ConnectWorker(&fake_worker, kWorkerTokenA));
  boost::json::object hello;
  hello["type"] = "hello";
  hello["protocol_version"] = 2;
  hello["machine_id"] = "machine-a";
  hello["hostname"] = "fake-host";
  hello["os"] = "linux";
  hello["arch"] = "x64";
  hello["worker_version"] = "0.1.0";
  hello["capabilities"] = boost::json::array{};
  boost::json::object repository;
  repository["name"] = "demo";
  repository["default_base_ref"] = "main";
  boost::json::array repositories;
  repositories.push_back(std::move(repository));
  hello["repositories"] = std::move(repositories);
  boost::json::object runtime;
  runtime["name"] = "fake";
  runtime["protocol_version"] = 1;
  runtime["available"] = true;
  boost::json::array runtimes;
  runtimes.push_back(std::move(runtime));
  hello["runtimes"] = std::move(runtimes);
  ASSERT_TRUE(fake_worker.Send(protocol::SerializeJson(hello)));
  std::string frame;
  ASSERT_TRUE(fake_worker.Recv(&frame));
  ASSERT_EQ(StringField(ParseObject(frame), "type"), "welcome");

  boost::json::value machines;
  ASSERT_TRUE(GetApiJson(cookie, "/api/machines", &machines));
  ASSERT_TRUE(machines.is_array());
  ASSERT_EQ(machines.get_array().size(), 1u);
  const boost::json::object machine = machines.get_array()[0].as_object();
  const boost::json::value* repos_value = machine.if_contains("repositories");
  ASSERT_NE(repos_value, nullptr);
  ASSERT_TRUE(repos_value->is_array());
  ASSERT_EQ(repos_value->get_array().size(), 1u);
  EXPECT_EQ(StringField(repos_value->get_array()[0].as_object(), "name"),
            "demo");
  const boost::json::value* runtimes_value = machine.if_contains("runtimes");
  ASSERT_NE(runtimes_value, nullptr);
  ASSERT_TRUE(runtimes_value->is_array());
  ASSERT_EQ(runtimes_value->get_array().size(), 1u);
  EXPECT_EQ(StringField(runtimes_value->get_array()[0].as_object(), "name"),
            "fake");
  EXPECT_EQ(
      runtimes_value->get_array()[0].as_object().if_contains("adapter"),
      nullptr);
  EXPECT_EQ(
      runtimes_value->get_array()[0].as_object().if_contains("capabilities"),
      nullptr);

  auto expect_post_error = [&](const std::string& target,
                               const std::string& body, unsigned status,
                               const std::string& code) {
    HttpResponse response;
    EXPECT_TRUE(PostApi(cookie, target, body, &response)) << target;
    EXPECT_EQ(response.status, status) << target << ": " << response.body;
    EXPECT_EQ(StringField(ParseObject(response.body), "error"), code)
        << target << ": " << response.body;
  };
  expect_post_error("/api/managed-sessions", "{bad", 400, "invalid_json");
  expect_post_error(
      "/api/managed-sessions",
      R"({"machine_id":"bad id","workspace_kind":"scratch","runtime":"fake"})",
      400, "invalid_request");
  expect_post_error(
      "/api/managed-sessions",
      R"({"machine_id":"machine-a","workspace_kind":"scratch","repo":"demo","runtime":"fake"})",
      400, "invalid_request");
  expect_post_error(
      "/api/managed-sessions",
      R"({"machine_id":"ghost","workspace_kind":"scratch","runtime":"fake"})",
      404, "machine_not_found");
  expect_post_error(
      "/api/managed-sessions",
      R"({"machine_id":"machine-a","workspace_kind":"scratch","runtime":"missing"})",
      400, "runtime_unavailable");
  expect_post_error(
      "/api/managed-sessions",
      R"({"machine_id":"machine-a","workspace_kind":"git","repo":"missing","base_ref":"main","runtime":"fake"})",
      400, "repository_unavailable");
  expect_post_error("/api/managed-sessions/missing/prompt",
                    R"({"prompt":"x"})", 404, "session_not_found");
  expect_post_error("/api/managed-sessions/missing/cancel", "{}", 404,
                    "session_not_found");
  expect_post_error("/api/managed-sessions/missing/close", "{}", 404,
                    "session_not_found");

  HttpResponse response;
  ASSERT_TRUE(GetApi(cookie,
                     "/api/managed-sessions/missing/items?after_seq=0",
                     &response));
  EXPECT_EQ(response.status, 404u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "session_not_found");
  ASSERT_TRUE(GetApi(cookie,
                     "/api/managed-sessions/missing/items?after_seq=-1",
                     &response));
  EXPECT_EQ(response.status, 400u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_query");

  fake_worker.Close();
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  expect_post_error(
      "/api/managed-sessions",
      R"({"machine_id":"machine-a","workspace_kind":"scratch","runtime":"fake"})",
      409, "machine_offline");
}

TEST_F(HubBlackBoxTest, ManagedSessionPermissionGatesApproveAndDeny) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker("permission"));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));
  std::string session_id;
  ASSERT_TRUE(CreateScratchManagedSession(cookie, &session_id));

  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"ask"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object waiting_session;
  ASSERT_TRUE(WaitForManagedSessionState(
      cookie, session_id, "waiting_gate", std::chrono::seconds(10),
      &waiting_session))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(StringField(waiting_session, "active_turn_id"), "turn-1");

  boost::json::object gate;
  ASSERT_TRUE(WaitForPendingSessionGate(cookie, session_id,
                                        std::chrono::seconds(5), &gate))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  const std::int64_t first_gate_id = IntField(gate, "id");
  EXPECT_GT(first_gate_id, 0);
  EXPECT_EQ(IntField(gate, "task_id"), 0);
  EXPECT_EQ(StringField(gate, "machine_id"), "machine-a");
  EXPECT_NE(StringField(gate, "risk_reason").find(
                "Fake extension confirmation"),
            std::string::npos);
  const boost::json::object operation = ObjectField(gate, "operation");
  EXPECT_EQ(StringField(operation, "permission_id"), "perm-1");
  const boost::json::object tool_call = ObjectField(operation, "tool_call");
  EXPECT_EQ(StringField(tool_call, "title"), "Fake extension confirmation");
  const boost::json::value* options = operation.if_contains("options");
  ASSERT_NE(options, nullptr);
  ASSERT_TRUE(options->is_array());
  EXPECT_EQ(options->get_array().size(), 2u);

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"busy"})", &response));
  EXPECT_EQ(response.status, 409u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "session_busy");

  ASSERT_TRUE(PostApi(
      cookie, "/api/gates/" + std::to_string(first_gate_id) + "/approve",
      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object approved = ParseObject(response.body);
  EXPECT_EQ(StringField(ObjectField(approved, "gate"), "state"), "approved");
  const boost::json::value* task_value = approved.if_contains("task");
  ASSERT_NE(task_value, nullptr);
  EXPECT_TRUE(task_value->is_null());

  boost::json::object idle_session;
  ASSERT_TRUE(WaitForSessionIdleAndItems(cookie, session_id, 3,
                                         std::chrono::seconds(10),
                                         &idle_session))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(IntField(idle_session, "last_item_seq"), 3);
  {
    boost::json::object page;
    ASSERT_TRUE(GetSessionItems(cookie, session_id, 0, 200, &page));
    const boost::json::array& items = page.at("items").as_array();
    ASSERT_EQ(items.size(), 3u);
    EXPECT_EQ(StringField(items[0].as_object(), "kind"), "user_message");
    EXPECT_EQ(StringField(items[1].as_object(), "kind"), "agent_message");
    EXPECT_EQ(StringField(
                  ObjectField(items[1].as_object(), "payload"), "text"),
              "PERMISSION_ALLOWED");
    EXPECT_EQ(StringField(items[2].as_object(), "kind"), "turn_end");
  }

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"ask again"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(WaitForManagedSessionState(
      cookie, session_id, "waiting_gate", std::chrono::seconds(10),
      nullptr));
  boost::json::object second_gate;
  ASSERT_TRUE(WaitForPendingSessionGate(cookie, session_id,
                                        std::chrono::seconds(5), &second_gate));
  const std::int64_t second_gate_id = IntField(second_gate, "id");
  EXPECT_GT(second_gate_id, first_gate_id);
  ASSERT_TRUE(PostApi(
      cookie, "/api/gates/" + std::to_string(second_gate_id) + "/deny",
      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(StringField(ObjectField(ParseObject(response.body), "gate"),
                        "state"),
            "denied");

  ASSERT_TRUE(WaitForSessionIdleAndItems(cookie, session_id, 6,
                                         std::chrono::seconds(10),
                                         &idle_session))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(IntField(idle_session, "last_item_seq"), 6);
  const boost::json::array& turns = idle_session.at("turns").as_array();
  ASSERT_EQ(turns.size(), 2u);
  EXPECT_EQ(StringField(turns[0].as_object(), "stop_reason"), "end_turn");
  EXPECT_EQ(StringField(turns[1].as_object(), "stop_reason"), "end_turn");
  {
    boost::json::object page;
    ASSERT_TRUE(GetSessionItems(cookie, session_id, 3, 200, &page));
    const boost::json::array& items = page.at("items").as_array();
    ASSERT_EQ(items.size(), 3u);
    EXPECT_EQ(StringField(
                  ObjectField(items[1].as_object(), "payload"), "text"),
              "PERMISSION_DENIED");
  }
}

TEST_F(HubBlackBoxTest, ManagedSessionCancelSlowTurn) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker("slow"));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));
  std::string session_id;
  ASSERT_TRUE(CreateScratchManagedSession(cookie, &session_id));

  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"run"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "turn_id"), "turn-1");

  bool saw_slow_start = false;
  const auto items_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < items_deadline) {
    boost::json::object page;
    if (GetSessionItems(cookie, session_id, 0, 200, &page)) {
      const boost::json::array& items = page.at("items").as_array();
      if (items.size() >= 2) {
        for (const boost::json::value& item_value : items) {
          const boost::json::object& item = item_value.as_object();
          if (StringField(item, "kind") == "agent_message" &&
              StringField(ObjectField(item, "payload"), "text") ==
                  "slow-start") {
            saw_slow_start = true;
          }
        }
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_TRUE(saw_slow_start)
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/cancel",
                      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object cancelled = ParseObject(response.body);
  EXPECT_EQ(StringField(cancelled, "turn_id"), "turn-1");
  EXPECT_TRUE(BoolField(cancelled, "accepted"));

  boost::json::object idle_session;
  ASSERT_TRUE(WaitForSessionIdleAndItems(cookie, session_id, 3,
                                         std::chrono::seconds(10),
                                         &idle_session))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_EQ(idle_session.at("turns").as_array().size(), 1u);
  const boost::json::object turn = idle_session.at("turns").as_array()[0].as_object();
  EXPECT_EQ(StringField(turn, "state"), "completed");
  EXPECT_EQ(StringField(turn, "stop_reason"), "cancelled");
  {
    boost::json::object page;
    ASSERT_TRUE(GetSessionItems(cookie, session_id, 0, 200, &page));
    const boost::json::array& items = page.at("items").as_array();
    ASSERT_EQ(items.size(), 3u);
    EXPECT_EQ(StringField(items[2].as_object(), "kind"), "turn_end");
    EXPECT_EQ(StringField(ObjectField(items[2].as_object(), "payload"),
                          "stop_reason"),
              "cancelled");
  }

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/cancel",
                      "{}", &response));
  EXPECT_EQ(response.status, 409u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "invalid_state");
}

TEST_F(HubBlackBoxTest, ManagedSessionRuntimeCrashMarksLost) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker("crash"));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));
  std::string session_id;
  ASSERT_TRUE(CreateScratchManagedSession(cookie, &session_id));

  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"boom"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;

  boost::json::object lost_session;
  ASSERT_TRUE(WaitForManagedSessionState(cookie, session_id, "lost",
                                         std::chrono::seconds(10),
                                         &lost_session))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(StringField(lost_session, "error_code"), "runtime_lost");
  EXPECT_EQ(StringField(lost_session, "active_turn_id"), "");
  const boost::json::array& turns = lost_session.at("turns").as_array();
  ASSERT_EQ(turns.size(), 1u);
  EXPECT_EQ(StringField(turns[0].as_object(), "stop_reason"), "runtime_lost");
  EXPECT_EQ(StringField(turns[0].as_object(), "error_code"), "runtime_lost");

  bool saw_error_item = false;
  bool saw_turn_end = false;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    boost::json::object page;
    if (GetSessionItems(cookie, session_id, 0, 200, &page)) {
      const boost::json::array& items = page.at("items").as_array();
      for (const boost::json::value& item_value : items) {
        const boost::json::object& item = item_value.as_object();
        const std::string kind = StringField(item, "kind");
        if (kind == "error") {
          EXPECT_EQ(StringField(ObjectField(item, "payload"), "code"),
                    "runtime_lost");
          saw_error_item = true;
        } else if (kind == "turn_end") {
          EXPECT_EQ(StringField(ObjectField(item, "payload"), "stop_reason"),
                    "runtime_lost");
          saw_turn_end = true;
        }
      }
      if (saw_error_item && saw_turn_end) {
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_TRUE(saw_error_item);
  EXPECT_TRUE(saw_turn_end);

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"again"})", &response));
  EXPECT_EQ(response.status, 409u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "invalid_state");
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/close",
                      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(StringField(ObjectField(ParseObject(response.body), "session"),
                        "state"),
            "closed");
}

TEST_F(HubBlackBoxTest, ManagedSessionRuntimeErrorCompletesTurn) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker("error"));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));
  std::string session_id;
  ASSERT_TRUE(CreateScratchManagedSession(cookie, &session_id));

  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"fail"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;

  boost::json::object idle_session;
  ASSERT_TRUE(WaitForSessionIdleAndItems(cookie, session_id, 3,
                                         std::chrono::seconds(10),
                                         &idle_session))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  const boost::json::array& turns = idle_session.at("turns").as_array();
  ASSERT_EQ(turns.size(), 1u);
  EXPECT_EQ(StringField(turns[0].as_object(), "state"), "completed");
  EXPECT_EQ(StringField(turns[0].as_object(), "stop_reason"), "error");
  EXPECT_EQ(StringField(turns[0].as_object(), "error_code"), "acp_error");
  EXPECT_NE(StringField(turns[0].as_object(), "error_message").find(
                "fake prompt failure"),
            std::string::npos);
  boost::json::object page;
  ASSERT_TRUE(GetSessionItems(cookie, session_id, 0, 200, &page));
  const boost::json::array& items = page.at("items").as_array();
  ASSERT_EQ(items.size(), 3u);
  EXPECT_EQ(StringField(items[1].as_object(), "kind"), "error");
  EXPECT_EQ(StringField(ObjectField(items[1].as_object(), "payload"), "code"),
            "acp_error");
  EXPECT_EQ(StringField(items[2].as_object(), "kind"), "turn_end");
  EXPECT_EQ(StringField(ObjectField(items[2].as_object(), "payload"),
                        "stop_reason"),
            "error");
}

TEST_F(HubBlackBoxTest, ManagedSessionWorkerDisconnectMarksLost) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker("slow"));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));
  std::string session_id;
  ASSERT_TRUE(CreateScratchManagedSession(cookie, &session_id));

  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"hold"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const auto items_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  bool saw_items = false;
  while (std::chrono::steady_clock::now() < items_deadline) {
    boost::json::object page;
    if (GetSessionItems(cookie, session_id, 0, 200, &page) &&
        page.at("items").as_array().size() >= 2) {
      saw_items = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_TRUE(saw_items)
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);

  worker_process_.Stop(false);
  boost::json::object lost_session;
  ASSERT_TRUE(WaitForManagedSessionState(cookie, session_id, "lost",
                                         std::chrono::seconds(10),
                                         &lost_session))
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(StringField(lost_session, "error_code"), "runtime_lost");
  const boost::json::array& turns = lost_session.at("turns").as_array();
  ASSERT_EQ(turns.size(), 1u);
  EXPECT_EQ(StringField(turns[0].as_object(), "stop_reason"), "runtime_lost");
  EXPECT_NE(StringField(turns[0].as_object(), "error_message").find(
                "worker connection closed"),
            std::string::npos);

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/close",
                      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(StringField(ObjectField(ParseObject(response.body), "session"),
                        "state"),
            "closed");
}

TEST_F(HubBlackBoxTest, ManagedSessionItemOutboxReplaysAfterHubRestart) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker("slow"));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));
  std::string session_id;
  ASSERT_TRUE(CreateScratchManagedSession(cookie, &session_id));

  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"hold"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const auto items_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  bool saw_items = false;
  while (std::chrono::steady_clock::now() < items_deadline) {
    boost::json::object page;
    if (GetSessionItems(cookie, session_id, 0, 200, &page) &&
        page.at("items").as_array().size() >= 2) {
      saw_items = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_TRUE(saw_items)
      << ReadFileOrEmpty(log_path_) << "\n"
      << ReadFileOrEmpty(worker_log_path_);

  // Stop the hub while the worker owns an active turn. The worker detects the
  // disconnect, finalizes the local turn into its durable item outbox, and
  // retries until the hub restarts on the same database.
  process_.Stop(false);
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  std::string error_text;
  ASSERT_TRUE(StartHub(port_, &error_text)) << error_text;
  const std::string restarted_cookie = LoginCookie();
  ASSERT_FALSE(restarted_cookie.empty());
  ASSERT_TRUE(WaitForOnlineMachine(restarted_cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForManagedSessionState(restarted_cookie, session_id, "lost",
                                         std::chrono::seconds(5)));

  bool saw_error_item = false;
  bool saw_turn_end = false;
  const auto replay_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < replay_deadline) {
    boost::json::object page;
    if (GetSessionItems(restarted_cookie, session_id, 0, 200, &page)) {
      saw_error_item = false;
      saw_turn_end = false;
      for (const boost::json::value& item_value :
           page.at("items").as_array()) {
        const boost::json::object& item = item_value.as_object();
        const std::string kind = StringField(item, "kind");
        if (kind == "error") {
          EXPECT_EQ(StringField(ObjectField(item, "payload"), "code"),
                    "runtime_lost");
          saw_error_item = true;
        } else if (kind == "turn_end") {
          EXPECT_EQ(StringField(ObjectField(item, "payload"), "stop_reason"),
                    "runtime_lost");
          saw_turn_end = true;
        }
      }
      if (saw_error_item && saw_turn_end) {
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
  EXPECT_TRUE(saw_error_item) << ReadFileOrEmpty(worker_log_path_);
  EXPECT_TRUE(saw_turn_end) << ReadFileOrEmpty(worker_log_path_);

  // The reconnected worker can still serve new managed sessions.
  std::string next_session;
  ASSERT_TRUE(CreateScratchManagedSession(restarted_cookie, &next_session));
  ASSERT_TRUE(PostApi(restarted_cookie,
                      "/api/managed-sessions/" + next_session + "/close",
                      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_TRUE(WaitForManagedSessionState(restarted_cookie, next_session,
                                         "closed", std::chrono::seconds(5)));
}

TEST_F(HubBlackBoxTest, ManagedSessionGitWorkspaceAndWorktree) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/git_repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string worktree_root = temp_dir_ + "/worktrees";
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker(
      "success", {"--repo", "demo=" + repo_path, "--git-command", git_path,
                   "--worktree-root", worktree_root}));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));

  HttpResponse response;
  ASSERT_TRUE(PostApi(
      cookie, "/api/managed-sessions",
      R"({"machine_id":"machine-a","workspace_kind":"git","repo":"demo","base_ref":"main","runtime":"fake"})",
      &response));
  ASSERT_EQ(response.status, 200u) << response.body
                                   << "\n"
                                   << ReadFileOrEmpty(worker_log_path_);
  const boost::json::object session =
      ObjectField(ParseObject(response.body), "session");
  const std::string session_id = StringField(session, "session_id");
  ASSERT_FALSE(session_id.empty());
  EXPECT_EQ(StringField(session, "state"), "idle");
  const boost::json::object workspace = ObjectField(session, "workspace");
  const std::int64_t workspace_id = IntField(session, "workspace_id");
  EXPECT_GT(workspace_id, 0);
  EXPECT_EQ(StringField(workspace, "kind"), "git");
  EXPECT_EQ(StringField(workspace, "repo"), "demo");
  EXPECT_EQ(StringField(workspace, "base_ref"), "main");
  EXPECT_EQ(StringField(workspace, "state"), "ready");
  const std::string expected_branch =
      "agent/machine-a-w" + std::to_string(workspace_id);
  EXPECT_EQ(StringField(workspace, "branch"), expected_branch);
  EXPECT_FALSE(StringField(workspace, "head_commit").empty());
  const std::filesystem::path expected_worktree =
      std::filesystem::path(worktree_root) / "demo" /
      ("machine-a-w" + std::to_string(workspace_id));
  std::error_code ec;
  EXPECT_TRUE(std::filesystem::is_directory(expected_worktree, ec));
  EXPECT_TRUE(std::filesystem::exists(expected_worktree / "README.md", ec));

  ASSERT_TRUE(PostApi(
      cookie, "/api/managed-sessions",
      R"({"machine_id":"machine-a","workspace_kind":"git","repo":"demo","base_ref":"missing-base","runtime":"fake"})",
      &response));
  EXPECT_EQ(response.status, 400u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "git_error");

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/close",
                      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
}

TEST_F(HubBlackBoxTest, ManagedSessionWorkspaceFilesGitDiffAndRemoval) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/m2_repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string worktree_root = temp_dir_ + "/m2_worktrees";
  const std::string git_log = temp_dir_ + "/m2_git.log";
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker(
      "success", {"--repo", "demo=" + repo_path, "--git-command", git_path,
                   "--worktree-root", worktree_root}));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));

  HttpResponse response;
  ASSERT_TRUE(PostApi(
      cookie, "/api/managed-sessions",
      R"({"machine_id":"machine-a","workspace_kind":"git","repo":"demo","base_ref":"main","runtime":"fake"})",
      &response));
  ASSERT_EQ(response.status, 200u) << response.body
                                   << "\n"
                                   << ReadFileOrEmpty(worker_log_path_);
  const boost::json::object session =
      ObjectField(ParseObject(response.body), "session");
  const std::string session_id = StringField(session, "session_id");
  const std::int64_t workspace_id = IntField(session, "workspace_id");
  const std::string branch = StringField(ObjectField(session, "workspace"),
                                         "branch");
  ASSERT_FALSE(session_id.empty());
  const std::filesystem::path worktree =
      std::filesystem::path(worktree_root) / "demo" /
      ("machine-a-w" + std::to_string(workspace_id));
  std::error_code ec;
  ASSERT_TRUE(std::filesystem::is_directory(worktree, ec))
      << worktree.string();
  ASSERT_EQ(branch,
            "agent/machine-a-w" + std::to_string(workspace_id));

  // Create workspace files directly in the worker worktree, as an agent or
  // developer would.
  std::filesystem::create_directories(worktree / "src", ec);
  ASSERT_FALSE(ec);
  {
    std::ofstream hello(worktree / "src" / "hello.txt",
                        std::ios::binary);
    ASSERT_TRUE(hello.good());
    hello << "hello world\n";
  }
  {
    std::ofstream readme(worktree / "README.md",
                         std::ios::binary | std::ios::app);
    ASSERT_TRUE(readme.good());
    readme << "changed line\n";
  }
  {
    std::ofstream binary(worktree / "src" / "data.bin",
                         std::ios::binary);
    ASSERT_TRUE(binary.good());
    binary.put('\0');
    binary.put('\x7f');
    binary.put('\xff');
  }
  {
    const std::string large(
        static_cast<std::size_t>(protocol::kMaxWorkspaceFileBytes) + 17,
        'a');
    std::ofstream large_file(worktree / "src" / "large.txt",
                             std::ios::binary);
    ASSERT_TRUE(large_file.good());
    large_file.write(large.data(),
                     static_cast<std::streamsize>(large.size()));
  }
  {
    std::ofstream untracked(worktree / "src" / "untracked.txt",
                            std::ios::binary);
    ASSERT_TRUE(untracked.good());
    untracked << "untracked file\n";
  }

  const std::string outside_secret = temp_dir_ + "/m2_outside_secret.txt";
  {
    std::ofstream secret(outside_secret, std::ios::binary);
    ASSERT_TRUE(secret.good());
    secret << "outside secret\n";
  }
  const std::string outside_dir = temp_dir_ + "/m2_outside_dir";
  std::filesystem::create_directories(outside_dir, ec);
  ASSERT_FALSE(ec);
  {
    std::ofstream secret(outside_dir + "/secret.txt", std::ios::binary);
    ASSERT_TRUE(secret.good());
    secret << "outside dir secret\n";
  }

  bool file_link_created = false;
  ec.clear();
  std::filesystem::create_symlink(outside_secret, worktree / "escape.txt",
                                  ec);
  if (!ec) {
    file_link_created =
        std::filesystem::is_symlink(
            std::filesystem::symlink_status(worktree / "escape.txt", ec));
  }
  bool dir_link_created = false;
  ec.clear();
  std::filesystem::create_directory_symlink(outside_dir,
                                            worktree / "escape_dir", ec);
  if (!ec) {
    dir_link_created =
        std::filesystem::is_symlink(
            std::filesystem::symlink_status(worktree / "escape_dir", ec));
  }
#ifdef _WIN32
  if (!dir_link_created) {
    std::error_code remove_ec;
    std::filesystem::remove(worktree / "escape_dir", remove_ec);
    const std::string link_native =
        (worktree / "escape_dir").make_preferred().string();
    const std::string target_native =
        std::filesystem::path(outside_dir).make_preferred().string();
    if (RunProcessArgs(
            {"cmd.exe", "/c", "mklink", "/J", link_native, target_native},
            git_log)) {
      std::error_code status_ec;
      dir_link_created =
          std::filesystem::exists(worktree / "escape_dir", status_ec);
    }
  }
#endif

  auto get_session_api = [&](const std::string& suffix,
                             HttpResponse* out) {
    return GetApi(cookie, "/api/managed-sessions/" + session_id + suffix,
                  out);
  };
  auto expect_api_error = [&](const std::string& method,
                              const std::string& target,
                              unsigned expected_status,
                              const std::string& expected_code) {
    HttpResponse local;
    if (method == "GET") {
      EXPECT_TRUE(GetApi(cookie, target, &local)) << target;
    } else if (method == "DELETE") {
      EXPECT_TRUE(DeleteApi(cookie, target, &local)) << target;
    } else {
      ADD_FAILURE() << "unexpected method " << method;
      return;
    }
    EXPECT_EQ(local.status, expected_status)
        << target << ": " << local.body;
    EXPECT_EQ(StringField(ParseObject(local.body), "error"), expected_code)
        << target << ": " << local.body;
  };

  // Tree/list at root and in a subdirectory. Entries are workspace-relative.
  ASSERT_TRUE(get_session_api("/files", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object root_list = ParseObject(response.body);
  EXPECT_EQ(StringField(root_list, "session_id"), session_id);
  EXPECT_EQ(IntField(root_list, "workspace_id"), workspace_id);
  EXPECT_EQ(StringField(root_list, "path"), "");
  EXPECT_FALSE(BoolField(root_list, "truncated"));
  const boost::json::value* root_entries_value =
      root_list.if_contains("entries");
  ASSERT_NE(root_entries_value, nullptr);
  ASSERT_TRUE(root_entries_value->is_array());
  auto find_entry = [](const boost::json::object& list,
                       const std::string& path) -> const boost::json::object* {
    const boost::json::value* entries = list.if_contains("entries");
    if (entries == nullptr || !entries->is_array()) {
      return nullptr;
    }
    for (const boost::json::value& item : entries->get_array()) {
      if (!item.is_object()) {
        continue;
      }
      const boost::json::value* item_path =
          item.as_object().if_contains("path");
      if (item_path != nullptr && item_path->is_string() &&
          item_path->as_string() == path) {
        return &item.as_object();
      }
    }
    return nullptr;
  };
  const boost::json::object* src_entry = find_entry(root_list, "src");
  ASSERT_NE(src_entry, nullptr) << response.body;
  EXPECT_EQ(StringField(*src_entry, "type"), "directory");
  EXPECT_EQ(StringField(*src_entry, "name"), "src");
  EXPECT_NE(find_entry(root_list, "README.md"), nullptr);
  for (const boost::json::value& item : root_entries_value->get_array()) {
    ASSERT_TRUE(item.is_object());
    const std::string entry_path =
        StringField(item.as_object(), "path");
    EXPECT_FALSE(entry_path.starts_with("/"));
    EXPECT_EQ(entry_path.find('\\'), std::string::npos);
    EXPECT_EQ(entry_path.find("C:"), std::string::npos);
    EXPECT_TRUE(entry_path == "README.md" || entry_path == "src" ||
                entry_path == "escape.txt" ||
                entry_path == "escape_dir")
        << "unexpected root entry: " << entry_path;
    if (entry_path == "escape.txt" || entry_path == "escape_dir") {
      ADD_FAILURE() << "escaping symlink/junction leaked into root listing: "
                    << entry_path;
    }
  }

  ASSERT_TRUE(get_session_api("/files?path=.", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "path"), "");

  ASSERT_TRUE(get_session_api("/files?path=src", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object src_list = ParseObject(response.body);
  EXPECT_EQ(StringField(src_list, "path"), "src");
  ASSERT_NE(find_entry(src_list, "src/hello.txt"), nullptr);
  ASSERT_NE(find_entry(src_list, "src/data.bin"), nullptr);
  ASSERT_NE(find_entry(src_list, "src/large.txt"), nullptr);
  ASSERT_NE(find_entry(src_list, "src/untracked.txt"), nullptr);

  ASSERT_TRUE(get_session_api("/files?limit=1", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object limited_list = ParseObject(response.body);
  EXPECT_TRUE(BoolField(limited_list, "truncated"));
  const boost::json::value* limited_entries =
      limited_list.if_contains("entries");
  ASSERT_NE(limited_entries, nullptr);
  ASSERT_TRUE(limited_entries->is_array());
  EXPECT_EQ(limited_entries->get_array().size(), 1u);
  expect_api_error("GET",
                   "/api/managed-sessions/" + session_id +
                       "/files?depth=999",
                   400, "invalid_request");
  expect_api_error("GET",
                   "/api/managed-sessions/" + session_id +
                       "/files?limit=5000",
                   400, "invalid_request");

  // Path validation rejects traversal, absolute, Windows drive, and backslash
  // paths before any host file can be reached.
  for (const std::string& bad_path :
       {std::string(".."), std::string("..%2Fm2_outside_secret.txt"),
        std::string("src%2F..%2F..%2Fm2_outside_secret.txt"),
        std::string("%2Fetc%2Fpasswd"),
        std::string("C%3A%5CWindows%5Cwin.ini"),
        std::string("src%5C..%5C..%5Cm2_outside_secret.txt")}) {
    expect_api_error("GET",
                     "/api/managed-sessions/" + session_id +
                         "/file?path=" + bad_path,
                     400, "path_outside_workspace");
    expect_api_error("GET",
                     "/api/managed-sessions/" + session_id +
                         "/files?path=" + bad_path,
                     400, "path_outside_workspace");
  }
  if (file_link_created) {
    expect_api_error("GET",
                     "/api/managed-sessions/" + session_id +
                         "/file?path=escape.txt",
                     400, "path_outside_workspace");
  }
  if (dir_link_created) {
    expect_api_error("GET",
                     "/api/managed-sessions/" + session_id +
                         "/files?path=escape_dir",
                     400, "path_outside_workspace");
  }

  // Text file read returns content with encoding/size metadata.
  ASSERT_TRUE(get_session_api("/file?path=src%2Fhello.txt", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object hello_file = ParseObject(response.body);
  EXPECT_EQ(StringField(hello_file, "path"), "src/hello.txt");
  ASSERT_TRUE(get_session_api("/file?path=.%2Fsrc%2Fhello.txt", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "path"),
            "src/hello.txt");
  EXPECT_EQ(StringField(hello_file, "content"), "hello world\n");
  EXPECT_EQ(StringField(hello_file, "encoding"), "utf-8");
  EXPECT_FALSE(BoolField(hello_file, "binary"));
  EXPECT_FALSE(BoolField(hello_file, "too_large"));
  EXPECT_FALSE(BoolField(hello_file, "truncated"));
  EXPECT_EQ(IntField(hello_file, "size"), 12);
  EXPECT_EQ(IntField(hello_file, "max_bytes"),
            static_cast<std::int64_t>(protocol::kMaxWorkspaceFileBytes));

  // Binary and oversized files return structured error states without bytes.
  ASSERT_TRUE(get_session_api("/file?path=src%2Fdata.bin", &response));
  EXPECT_NE(response.status, 200u) << response.body;
  boost::json::object binary_body = ParseObject(response.body);
  EXPECT_EQ(StringField(binary_body, "error"), "binary_file");
  EXPECT_TRUE(BoolField(binary_body, "binary"));
  EXPECT_FALSE(BoolField(binary_body, "too_large"));
  EXPECT_EQ(IntField(binary_body, "size"), 3);
  EXPECT_FALSE(binary_body.contains("content"));

  ASSERT_TRUE(get_session_api("/file?path=src%2Flarge.txt", &response));
  EXPECT_NE(response.status, 200u) << response.body;
  boost::json::object large_body = ParseObject(response.body);
  EXPECT_EQ(StringField(large_body, "error"), "file_too_large");
  EXPECT_TRUE(BoolField(large_body, "too_large"));
  EXPECT_FALSE(BoolField(large_body, "binary"));
  EXPECT_GT(IntField(large_body, "size"),
            static_cast<std::int64_t>(protocol::kMaxWorkspaceFileBytes));
  EXPECT_EQ(IntField(large_body, "max_bytes"),
            static_cast<std::int64_t>(protocol::kMaxWorkspaceFileBytes));
  EXPECT_FALSE(large_body.contains("content"));

  // Git status exposes tracked and untracked entries with workspace-relative
  // paths; clean is false while changes exist.
  ASSERT_TRUE(get_session_api("/git/status", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object status_body = ParseObject(response.body);
  EXPECT_FALSE(BoolField(status_body, "clean"));
  const boost::json::value* status_entries =
      status_body.if_contains("entries");
  ASSERT_NE(status_entries, nullptr);
  ASSERT_TRUE(status_entries->is_array());
  bool found_readme_modified = false;
  bool found_untracked = false;
  for (const boost::json::value& item : status_entries->get_array()) {
    ASSERT_TRUE(item.is_object());
    const boost::json::object& entry = item.as_object();
    const std::string entry_path = StringField(entry, "path");
    EXPECT_FALSE(entry_path.starts_with("/"));
    EXPECT_EQ(entry_path.find('\\'), std::string::npos);
    if (entry_path == "README.md" &&
        StringField(entry, "state") == "modified" &&
        !BoolField(entry, "untracked")) {
      found_readme_modified = true;
    }
    if (entry_path == "src/untracked.txt" &&
        StringField(entry, "state") == "untracked" &&
        BoolField(entry, "untracked")) {
      found_untracked = true;
    }
  }
  EXPECT_TRUE(found_readme_modified) << response.body;
  EXPECT_TRUE(found_untracked) << response.body;

  ASSERT_TRUE(get_session_api("/git/status?path=src", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object scoped_status = ParseObject(response.body);
  const boost::json::value* scoped_entries =
      scoped_status.if_contains("entries");
  ASSERT_NE(scoped_entries, nullptr);
  ASSERT_TRUE(scoped_entries->is_array());
  EXPECT_FALSE(scoped_entries->get_array().empty());
  for (const boost::json::value& item : scoped_entries->get_array()) {
    ASSERT_TRUE(item.is_object());
    const std::string entry_path =
        StringField(item.as_object(), "path");
    EXPECT_TRUE(entry_path == "src" || entry_path.starts_with("src/"))
        << entry_path;
  }

  // Git diff includes tracked README changes and lists untracked files
  // separately without folding their contents into the patch.
  ASSERT_TRUE(get_session_api("/git/diff", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object diff_body = ParseObject(response.body);
  EXPECT_TRUE(BoolField(diff_body, "has_changes"));
  EXPECT_FALSE(BoolField(diff_body, "truncated"));
  const std::string diff_text = StringField(diff_body, "diff");
  EXPECT_NE(diff_text.find("diff --git a/README.md b/README.md"),
            std::string::npos) << diff_text;
  EXPECT_NE(diff_text.find("+changed line"), std::string::npos)
      << diff_text;
  EXPECT_EQ(diff_text.find("untracked file"), std::string::npos)
      << diff_text;
  const boost::json::value* untracked_value =
      diff_body.if_contains("untracked");
  ASSERT_NE(untracked_value, nullptr);
  ASSERT_TRUE(untracked_value->is_array());
  bool listed_untracked = false;
  for (const boost::json::value& item : untracked_value->get_array()) {
    ASSERT_TRUE(item.is_string());
    if (item.as_string() == "src/untracked.txt") {
      listed_untracked = true;
    }
  }
  EXPECT_TRUE(listed_untracked) << response.body;
  EXPECT_EQ(IntField(diff_body, "max_bytes"),
            static_cast<std::int64_t>(protocol::kMaxWorkspaceGitOutputBytes));

  // Removal is refused while the session is active.
  ASSERT_TRUE(DeleteApi(
      cookie, "/api/managed-sessions/" + session_id + "/workspace",
      &response));
  EXPECT_EQ(response.status, 409u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "workspace_busy");
  EXPECT_TRUE(std::filesystem::is_directory(worktree, ec));

  // Closing keeps the worktree and branch.
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/close",
                      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(StringField(ObjectField(ParseObject(response.body), "session"),
                        "state"),
            "closed");
  EXPECT_TRUE(std::filesystem::is_directory(worktree, ec));

  // Removal is refused while uncommitted changes exist.
  ASSERT_TRUE(DeleteApi(
      cookie, "/api/managed-sessions/" + session_id + "/workspace",
      &response));
  EXPECT_EQ(response.status, 409u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "workspace_busy");
  EXPECT_TRUE(std::filesystem::is_directory(worktree, ec));

  // Commit the workspace changes, then explicit removal succeeds. The branch
  // survives in the repository while the worktree directory is deleted.
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "-C", worktree.string(), "add", "-A"}, git_log));
  ASSERT_TRUE(RunProcessArgs(
      {git_path, "-C", worktree.string(), "commit", "-m",
       "workspace changes"},
      git_log));
  ASSERT_TRUE(get_session_api("/git/status", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_TRUE(BoolField(ParseObject(response.body), "clean"));
  ASSERT_TRUE(get_session_api("/git/diff", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object clean_diff = ParseObject(response.body);
  EXPECT_FALSE(BoolField(clean_diff, "has_changes"));
  EXPECT_TRUE(StringField(clean_diff, "diff").empty());
  {
    const boost::json::value* untracked = clean_diff.if_contains("untracked");
    ASSERT_NE(untracked, nullptr);
    ASSERT_TRUE(untracked->is_array());
    EXPECT_TRUE(untracked->get_array().empty());
  }

  ASSERT_TRUE(DeleteApi(
      cookie, "/api/managed-sessions/" + session_id + "/workspace",
      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object removed_body = ParseObject(response.body);
  EXPECT_TRUE(BoolField(removed_body, "ok"));
  EXPECT_EQ(StringField(ObjectField(removed_body, "workspace"), "state"),
            "removed");
  EXPECT_EQ(StringField(
                ObjectField(ObjectField(removed_body, "session"), "workspace"),
                "state"),
            "removed");
  EXPECT_FALSE(std::filesystem::exists(worktree, ec));
  EXPECT_TRUE(RunProcessArgs(
      {git_path, "-C", repo_path, "rev-parse", "--verify",
       "refs/heads/" + branch},
      git_log));

  ASSERT_TRUE(get_session_api("", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(StringField(ObjectField(ParseObject(response.body), "workspace"),
                        "state"),
            "removed");
  expect_api_error("GET",
                   "/api/managed-sessions/" + session_id + "/files",
                   409, "workspace_not_ready");
  expect_api_error("DELETE",
                   "/api/managed-sessions/" + session_id + "/workspace",
                   409, "workspace_not_ready");
}

TEST_F(HubBlackBoxTest, ManagedSessionScratchWorkspaceFilesAndRemoval) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string worktree_root = temp_dir_ + "/scratch_worktrees";
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker(
      "success", {"--worktree-root", worktree_root}));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));

  std::string session_id;
  HttpResponse response;
  ASSERT_TRUE(PostApi(
      cookie, "/api/managed-sessions",
      R"({"machine_id":"machine-a","workspace_kind":"scratch","runtime":"fake"})",
      &response));
  ASSERT_EQ(response.status, 200u) << response.body
                                   << "\n"
                                   << ReadFileOrEmpty(worker_log_path_);
  boost::json::object created = ParseObject(response.body);
  const boost::json::object session = ObjectField(created, "session");
  session_id = StringField(session, "session_id");
  const std::int64_t workspace_id = IntField(session, "workspace_id");
  ASSERT_FALSE(session_id.empty());
  const std::filesystem::path scratch_dir =
      std::filesystem::path(worktree_root) / "scratch" /
      ("w" + std::to_string(workspace_id));
  std::error_code ec;
  ASSERT_TRUE(std::filesystem::is_directory(scratch_dir, ec));
  {
    std::ofstream note(scratch_dir / "note.txt", std::ios::binary);
    ASSERT_TRUE(note.good());
    note << "scratch note\n";
  }

  ASSERT_TRUE(GetApi(cookie,
                     "/api/managed-sessions/" + session_id + "/files",
                     &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object list = ParseObject(response.body);
  const boost::json::value* entries = list.if_contains("entries");
  ASSERT_NE(entries, nullptr);
  ASSERT_TRUE(entries->is_array());
  ASSERT_EQ(entries->get_array().size(), 1u);
  const boost::json::object entry = entries->get_array()[0].as_object();
  EXPECT_EQ(StringField(entry, "path"), "note.txt");
  EXPECT_EQ(StringField(entry, "type"), "file");

  ASSERT_TRUE(GetApi(cookie,
                     "/api/managed-sessions/" + session_id +
                         "/file?path=note.txt",
                     &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "content"),
            "scratch note\n");

  // Git operations are unavailable for scratch workspaces and fail with the
  // stable git_error code.
  ASSERT_TRUE(GetApi(cookie,
                     "/api/managed-sessions/" + session_id + "/git/status",
                     &response));
  EXPECT_EQ(response.status, 400u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "git_error");
  ASSERT_TRUE(GetApi(cookie,
                     "/api/managed-sessions/" + session_id + "/git/diff",
                     &response));
  EXPECT_EQ(response.status, 400u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "git_error");

  // Active session blocks removal.
  ASSERT_TRUE(DeleteApi(
      cookie, "/api/managed-sessions/" + session_id + "/workspace",
      &response));
  EXPECT_EQ(response.status, 409u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "workspace_busy");
  EXPECT_TRUE(std::filesystem::is_directory(scratch_dir, ec));

  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/close",
                      "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  ASSERT_TRUE(std::filesystem::is_directory(scratch_dir, ec));

  ASSERT_TRUE(DeleteApi(
      cookie, "/api/managed-sessions/" + session_id + "/workspace",
      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(StringField(ObjectField(ParseObject(response.body), "workspace"),
                        "state"),
            "removed");
  EXPECT_FALSE(std::filesystem::exists(scratch_dir, ec));
}

TEST_F(HubBlackBoxTest, ManagedSessionProtocolCreateItemAckDedupAndClose) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());

  WsClient fake_worker;
  ASSERT_TRUE(ConnectWorker(&fake_worker, kWorkerTokenA));
  boost::json::object hello;
  hello["type"] = "hello";
  hello["protocol_version"] = 2;
  hello["machine_id"] = "machine-a";
  hello["hostname"] = "fake-host";
  hello["os"] = "linux";
  hello["arch"] = "x64";
  hello["worker_version"] = "0.1.0";
  hello["capabilities"] = boost::json::array{};
  boost::json::object runtime;
  runtime["name"] = "fake";
  runtime["protocol_version"] = 1;
  runtime["available"] = true;
  boost::json::array runtimes;
  runtimes.push_back(std::move(runtime));
  hello["runtimes"] = std::move(runtimes);
  ASSERT_TRUE(fake_worker.Send(protocol::SerializeJson(hello)));
  std::string frame;
  ASSERT_TRUE(fake_worker.Recv(&frame));
  ASSERT_EQ(StringField(ParseObject(frame), "type"), "welcome");

  HttpResponse create_response;
  bool create_ok = false;
  std::thread create_thread([&]() {
    create_ok = PostApi(
        cookie, "/api/managed-sessions",
        R"({"machine_id":"machine-a","workspace_kind":"scratch","runtime":"fake"})",
        &create_response);
  });
  std::string create_frame;
  const bool got_create = fake_worker.Recv(&create_frame);
  std::string created_session_id;
  if (got_create) {
    const boost::json::object object = ParseObject(create_frame);
    EXPECT_EQ(StringField(object, "type"), "managed_session_create");
    const auto request = protocol::ParseManagedSessionCreate(object);
    EXPECT_TRUE(request.ok()) << request.error();
    if (request.ok()) {
      created_session_id = request.value().session_id;
      protocol::ManagedSessionCreated created;
      created.session_id = request.value().session_id;
      created.workspace_id = request.value().workspace_id;
      created.workspace_kind = request.value().workspace_kind;
      created.repo = request.value().repo;
      created.base_ref = request.value().base_ref;
      created.runtime = request.value().runtime;
      created.runtime_protocol_version = 1;
      created.agent_name = "fake-agent";
      created.agent_version = "0.0.1";
      fake_worker.Send(protocol::BuildManagedSessionCreated(
          created, StringField(object, "correlation_id")));
    }
  }
  create_thread.join();
  ASSERT_TRUE(got_create);
  ASSERT_TRUE(create_ok);
  ASSERT_EQ(create_response.status, 200u) << create_response.body;
  ASSERT_FALSE(created_session_id.empty());

  protocol::SessionItem item_one;
  item_one.item_id = "item-1";
  item_one.item_seq = 1;
  item_one.turn_id = "turn-1";
  item_one.kind = "agent_message";
  item_one.payload["text"] = "first";
  item_one.completed = false;
  protocol::SessionItemUpsert upsert;
  upsert.session_id = created_session_id;
  upsert.outbox_seq = 1;
  upsert.item = item_one;
  ASSERT_TRUE(fake_worker.Send(protocol::BuildSessionItemUpsert(upsert)));
  ASSERT_TRUE(fake_worker.Recv(&frame));
  {
    const auto ack = protocol::ParseSessionItemAck(ParseObject(frame));
    ASSERT_TRUE(ack.ok()) << ack.error();
    EXPECT_EQ(ack.value().session_id, created_session_id);
    EXPECT_EQ(ack.value().acked_outbox_seq, 1);
  }

  // Replaying the same outbox record is idempotent and re-acknowledges it.
  ASSERT_TRUE(fake_worker.Send(protocol::BuildSessionItemUpsert(upsert)));
  ASSERT_TRUE(fake_worker.Recv(&frame));
  {
    const auto ack = protocol::ParseSessionItemAck(ParseObject(frame));
    ASSERT_TRUE(ack.ok()) << ack.error();
    EXPECT_EQ(ack.value().acked_outbox_seq, 1);
  }

  upsert.outbox_seq = 2;
  upsert.item.payload["text"] = "second";
  upsert.item.completed = true;
  ASSERT_TRUE(fake_worker.Send(protocol::BuildSessionItemUpsert(upsert)));
  ASSERT_TRUE(fake_worker.Recv(&frame));
  {
    const auto ack = protocol::ParseSessionItemAck(ParseObject(frame));
    ASSERT_TRUE(ack.ok()) << ack.error();
    EXPECT_EQ(ack.value().acked_outbox_seq, 2);
  }

  protocol::SessionItem item_two;
  item_two.item_id = "item-2";
  item_two.item_seq = 2;
  item_two.turn_id = "turn-1";
  item_two.kind = "tool_call";
  item_two.payload["title"] = "tool";
  item_two.completed = true;
  upsert.outbox_seq = 3;
  upsert.item = item_two;
  ASSERT_TRUE(fake_worker.Send(protocol::BuildSessionItemUpsert(upsert)));
  ASSERT_TRUE(fake_worker.Recv(&frame));
  {
    const auto ack = protocol::ParseSessionItemAck(ParseObject(frame));
    ASSERT_TRUE(ack.ok()) << ack.error();
    EXPECT_EQ(ack.value().acked_outbox_seq, 3);
  }

  // An older replay still acknowledges the highest stored outbox cursor.
  upsert.outbox_seq = 1;
  upsert.item = item_one;
  ASSERT_TRUE(fake_worker.Send(protocol::BuildSessionItemUpsert(upsert)));
  ASSERT_TRUE(fake_worker.Recv(&frame));
  {
    const auto ack = protocol::ParseSessionItemAck(ParseObject(frame));
    ASSERT_TRUE(ack.ok()) << ack.error();
    EXPECT_EQ(ack.value().acked_outbox_seq, 2);
  }

  upsert.outbox_seq = 4;
  upsert.item = item_one;
  upsert.item.item_seq = 9;
  ASSERT_TRUE(fake_worker.Send(protocol::BuildSessionItemUpsert(upsert)));
  ASSERT_TRUE(fake_worker.Recv(&frame));
  {
    const boost::json::object object = ParseObject(frame);
    EXPECT_EQ(StringField(object, "type"), "error");
    EXPECT_EQ(StringField(object, "code"), "item_seq_conflict");
  }

  HttpResponse items_response;
  ASSERT_TRUE(GetApi(
      cookie,
      "/api/managed-sessions/" + created_session_id + "/items?after_seq=0",
      &items_response));
  ASSERT_EQ(items_response.status, 200u) << items_response.body;
  const boost::json::object page = ParseObject(items_response.body);
  const boost::json::array& items = page.at("items").as_array();
  ASSERT_EQ(items.size(), 2u);
  const boost::json::object first = items[0].as_object();
  EXPECT_EQ(StringField(first, "kind"), "agent_message");
  EXPECT_EQ(StringField(ObjectField(first, "payload"), "text"), "second");
  EXPECT_TRUE(BoolField(first, "completed"));
  EXPECT_EQ(IntField(first, "outbox_seq"), 2);
  EXPECT_EQ(StringField(items[1].as_object(), "kind"), "tool_call");
  EXPECT_EQ(IntField(page, "next_cursor"), 2);
  EXPECT_FALSE(BoolField(page, "has_more"));

  HttpResponse close_response;
  bool close_ok = false;
  std::thread close_thread([&]() {
    close_ok = PostApi(cookie,
                       "/api/managed-sessions/" + created_session_id + "/close",
                       "{}", &close_response);
  });
  std::string close_frame;
  const bool got_close = fake_worker.Recv(&close_frame);
  if (got_close) {
    const boost::json::object object = ParseObject(close_frame);
    EXPECT_EQ(StringField(object, "type"), "managed_session_close");
    protocol::ManagedSessionClosed closed;
    closed.session_id = created_session_id;
    fake_worker.Send(protocol::BuildManagedSessionClosed(
        closed, StringField(object, "correlation_id")));
  }
  close_thread.join();
  ASSERT_TRUE(got_close);
  ASSERT_TRUE(close_ok);
  ASSERT_EQ(close_response.status, 200u) << close_response.body;
  EXPECT_EQ(StringField(ObjectField(ParseObject(close_response.body), "session"),
                        "state"),
            "closed");
}

TEST_F(HubBlackBoxTest, RuntimeAdapterCapabilitiesAndGates) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());

  WsClient fake_worker;
  ASSERT_TRUE(ConnectWorker(&fake_worker, kWorkerTokenA));
  boost::json::object hello;
  hello["type"] = "hello";
  hello["protocol_version"] = 2;
  hello["machine_id"] = "machine-a";
  hello["hostname"] = "fake-host";
  hello["os"] = "linux";
  hello["arch"] = "x64";
  hello["worker_version"] = "0.1.0";
  hello["capabilities"] = boost::json::array{};
  boost::json::object legacy_runtime;
  legacy_runtime["name"] = "legacy";
  legacy_runtime["protocol_version"] = 1;
  legacy_runtime["available"] = true;
  boost::json::object limited_runtime;
  limited_runtime["name"] = "limited";
  limited_runtime["protocol_version"] = 1;
  limited_runtime["available"] = true;
  limited_runtime["adapter"] = "external-attach";
  boost::json::object limited_capabilities;
  limited_capabilities["view_events"] = true;
  limited_capabilities["inbox_messages"] = true;
  limited_runtime["capabilities"] = std::move(limited_capabilities);
  boost::json::object custom_runtime;
  custom_runtime["name"] = "custom";
  custom_runtime["protocol_version"] = 1;
  custom_runtime["available"] = true;
  custom_runtime["adapter"] = "custom-adapter";
  boost::json::array runtimes;
  runtimes.push_back(std::move(legacy_runtime));
  runtimes.push_back(std::move(limited_runtime));
  runtimes.push_back(std::move(custom_runtime));
  hello["runtimes"] = std::move(runtimes);
  ASSERT_TRUE(fake_worker.Send(protocol::SerializeJson(hello)));
  std::string frame;
  ASSERT_TRUE(fake_worker.Recv(&frame));
  ASSERT_EQ(StringField(ParseObject(frame), "type"), "welcome");

  boost::json::value machines;
  ASSERT_TRUE(GetApiJson(cookie, "/api/machines", &machines));
  ASSERT_TRUE(machines.is_array());
  ASSERT_EQ(machines.get_array().size(), 1u);
  const boost::json::object machine = machines.get_array()[0].as_object();
  const boost::json::value* runtimes_value = machine.if_contains("runtimes");
  ASSERT_NE(runtimes_value, nullptr);
  ASSERT_TRUE(runtimes_value->is_array());
  ASSERT_EQ(runtimes_value->get_array().size(), 3u);
  const boost::json::object legacy_descriptor =
      runtimes_value->get_array()[0].as_object();
  EXPECT_EQ(StringField(legacy_descriptor, "name"), "legacy");
  EXPECT_EQ(legacy_descriptor.if_contains("adapter"), nullptr);
  EXPECT_EQ(legacy_descriptor.if_contains("capabilities"), nullptr);
  const boost::json::object limited_descriptor =
      runtimes_value->get_array()[1].as_object();
  EXPECT_EQ(StringField(limited_descriptor, "name"), "limited");
  EXPECT_EQ(StringField(limited_descriptor, "adapter"), "external-attach");
  const boost::json::object limited_descriptor_caps =
      ObjectField(limited_descriptor, "capabilities");
  EXPECT_TRUE(BoolField(limited_descriptor_caps, "inbox_messages"));
  EXPECT_FALSE(BoolField(limited_descriptor_caps, "can_prompt"));
  const boost::json::object custom_descriptor =
      runtimes_value->get_array()[2].as_object();
  EXPECT_EQ(StringField(custom_descriptor, "name"), "custom");
  EXPECT_EQ(StringField(custom_descriptor, "adapter"), "custom-adapter");
  EXPECT_EQ(custom_descriptor.if_contains("capabilities"), nullptr);

  auto create_session = [&](const std::string& runtime) {
    boost::json::object result;
    HttpResponse response;
    bool request_ok = false;
    std::thread request_thread([&]() {
      const std::string body =
          std::string(R"({"machine_id":"machine-a","workspace_kind":"scratch","runtime":")") +
          runtime + "\"}";
      request_ok =
          PostApi(cookie, "/api/managed-sessions", body, &response);
    });
    std::string create_frame;
    const bool got_create = fake_worker.Recv(&create_frame);
    if (got_create) {
      const boost::json::object object = ParseObject(create_frame);
      EXPECT_EQ(StringField(object, "type"), "managed_session_create");
      auto request = protocol::ParseManagedSessionCreate(object);
      EXPECT_TRUE(request.ok()) << request.error();
      if (request.ok()) {
        protocol::ManagedSessionCreated created;
        created.session_id = request.value().session_id;
        created.workspace_id = request.value().workspace_id;
        created.workspace_kind = request.value().workspace_kind;
        created.repo = request.value().repo;
        created.base_ref = request.value().base_ref;
        created.runtime = request.value().runtime;
        created.runtime_protocol_version = 1;
        created.agent_name = "fake-agent";
        created.agent_version = "0.0.1";
        EXPECT_TRUE(fake_worker.Send(protocol::BuildManagedSessionCreated(
            created, StringField(object, "correlation_id"))));
      }
    }
    request_thread.join();
    EXPECT_TRUE(got_create);
    EXPECT_TRUE(request_ok);
    EXPECT_EQ(response.status, 200u) << response.body;
    if (response.status == 200u) {
      result = ObjectField(ParseObject(response.body), "session");
    }
    return result;
  };

  const boost::json::object limited_session = create_session("limited");
  ASSERT_FALSE(limited_session.empty());
  const std::string limited_id = StringField(limited_session, "session_id");
  ASSERT_FALSE(limited_id.empty());
  EXPECT_EQ(StringField(limited_session, "adapter"), "external-attach");
  const boost::json::object limited_caps =
      ObjectField(limited_session, "capabilities");
  EXPECT_TRUE(BoolField(limited_caps, "view_events"));
  EXPECT_TRUE(BoolField(limited_caps, "inbox_messages"));
  EXPECT_FALSE(BoolField(limited_caps, "can_prompt"));
  EXPECT_FALSE(BoolField(limited_caps, "can_cancel"));
  EXPECT_FALSE(BoolField(limited_caps, "can_close"));
  EXPECT_FALSE(BoolField(limited_caps, "streaming_items"));
  EXPECT_FALSE(BoolField(limited_caps, "permission_gates"));
  EXPECT_FALSE(BoolField(limited_caps, "workspace_files"));
  EXPECT_FALSE(BoolField(limited_caps, "workspace_git"));
  EXPECT_FALSE(BoolField(limited_caps, "workspace_remove"));
  EXPECT_FALSE(BoolField(limited_caps, "resume_history"));

  const boost::json::object legacy_session = create_session("legacy");
  ASSERT_FALSE(legacy_session.empty());
  EXPECT_EQ(StringField(legacy_session, "adapter"), "acp-managed");
  const boost::json::object legacy_caps =
      ObjectField(legacy_session, "capabilities");
  EXPECT_TRUE(BoolField(legacy_caps, "can_prompt"));
  EXPECT_TRUE(BoolField(legacy_caps, "can_cancel"));
  EXPECT_TRUE(BoolField(legacy_caps, "can_close"));
  EXPECT_TRUE(BoolField(legacy_caps, "streaming_items"));
  EXPECT_TRUE(BoolField(legacy_caps, "permission_gates"));
  EXPECT_TRUE(BoolField(legacy_caps, "workspace_files"));
  EXPECT_TRUE(BoolField(legacy_caps, "workspace_git"));
  EXPECT_TRUE(BoolField(legacy_caps, "workspace_remove"));
  EXPECT_FALSE(BoolField(legacy_caps, "inbox_messages"));
  EXPECT_FALSE(BoolField(legacy_caps, "resume_history"));

  const boost::json::object custom_session = create_session("custom");
  ASSERT_FALSE(custom_session.empty());
  const std::string custom_id = StringField(custom_session, "session_id");
  ASSERT_FALSE(custom_id.empty());
  EXPECT_EQ(StringField(custom_session, "adapter"), "custom-adapter");
  const boost::json::object custom_caps =
      ObjectField(custom_session, "capabilities");
  EXPECT_TRUE(BoolField(custom_caps, "view_events"));
  EXPECT_FALSE(BoolField(custom_caps, "can_prompt"));
  EXPECT_FALSE(BoolField(custom_caps, "can_cancel"));
  EXPECT_FALSE(BoolField(custom_caps, "can_close"));
  EXPECT_FALSE(BoolField(custom_caps, "streaming_items"));
  EXPECT_FALSE(BoolField(custom_caps, "permission_gates"));
  EXPECT_FALSE(BoolField(custom_caps, "workspace_files"));
  EXPECT_FALSE(BoolField(custom_caps, "workspace_git"));
  EXPECT_FALSE(BoolField(custom_caps, "workspace_remove"));
  EXPECT_FALSE(BoolField(custom_caps, "inbox_messages"));
  EXPECT_FALSE(BoolField(custom_caps, "resume_history"));

  auto expect_capability_error = [&](const std::string& method,
                                     const std::string& target,
                                     const std::string& body = "{}") {
    HttpResponse response;
    bool request_ok = false;
    if (method == "GET") {
      request_ok = GetApi(cookie, target, &response);
    } else if (method == "DELETE") {
      request_ok = DeleteApi(cookie, target, &response);
    } else {
      request_ok = PostApi(cookie, target, body, &response);
    }
    EXPECT_TRUE(request_ok) << method << " " << target;
    EXPECT_EQ(response.status, 409u)
        << method << " " << target << ": " << response.body;
    EXPECT_EQ(StringField(ParseObject(response.body), "error"),
              "capability_not_supported")
        << method << " " << target << ": " << response.body;
  };
  const std::string limited_base =
      "/api/managed-sessions/" + limited_id;
  expect_capability_error("POST", limited_base + "/prompt",
                          R"({"prompt":"ping"})");
  for (const char* suffix : {
           "/cancel",
           "/close",
           "/workspace",
           "/workspace/remove",
       }) {
    expect_capability_error("POST", limited_base + suffix);
  }
  for (const char* suffix : {
           "/items?after_seq=0",
           "/workspace/files",
           "/workspace/file?path=README.md",
           "/files",
           "/file?path=README.md",
           "/workspace/git/status",
           "/workspace/git/diff?path=README.md",
           "/git/status",
           "/git/diff?path=README.md",
       }) {
    expect_capability_error("GET", limited_base + suffix);
  }
  for (const char* suffix : {"/workspace", "/workspace/remove"}) {
    expect_capability_error("DELETE", limited_base + suffix);
  }
  expect_capability_error(
      "GET", "/api/managed-sessions/" + custom_id + "/items");
  for (const char* runtime : {"legacy", "limited", "custom"}) {
    expect_capability_error(
        "POST", "/api/managed-sessions",
        std::string(R"({"machine_id":"machine-a","workspace_kind":"scratch","runtime":")") +
            runtime +
            R"(","resume_history_session_id":"history-1"})");
  }

  boost::json::value detail;
  ASSERT_TRUE(GetApiJson(cookie, "/api/managed-sessions/" + limited_id,
                         &detail));
  ASSERT_TRUE(detail.is_object());
  EXPECT_EQ(StringField(detail.as_object(), "adapter"), "external-attach");
  EXPECT_FALSE(BoolField(ObjectField(detail.as_object(), "capabilities"),
                         "can_prompt"));

  protocol::PermissionRequest permission;
  permission.session_id = limited_id;
  permission.permission_id = "perm-1";
  permission.tool_call["name"] = "bash";
  permission.options = boost::json::array{};
  permission.risk_reason = "test capability gate";
  ASSERT_TRUE(fake_worker.Send(
      protocol::BuildPermissionRequestFrame(permission, "perm-gate")));
  ASSERT_TRUE(fake_worker.Recv(&frame));
  const boost::json::object permission_error = ParseObject(frame);
  EXPECT_EQ(StringField(permission_error, "type"), "error");
  EXPECT_EQ(StringField(permission_error, "code"),
            "capability_not_supported");
  EXPECT_EQ(StringField(permission_error, "correlation_id"), "perm-gate");
}

TEST_F(HubBlackBoxTest, ManagedSessionUiNotifications) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker("success"));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));
  WsClient ui;
  ASSERT_TRUE(ConnectUi(&ui, cookie));

  std::string session_id;
  ASSERT_TRUE(CreateScratchManagedSession(cookie, &session_id));
  HttpResponse response;
  ASSERT_TRUE(PostApi(cookie,
                      "/api/managed-sessions/" + session_id + "/prompt",
                      R"({"prompt":"notify"})", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object idle_session;
  ASSERT_TRUE(WaitForSessionIdleAndItems(cookie, session_id, 6,
                                         std::chrono::seconds(10),
                                         &idle_session));

  bool saw_managed_session = false;
  bool saw_session_item = false;
  bool saw_session_delta = false;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline &&
         !(saw_managed_session && saw_session_item && saw_session_delta)) {
    std::string frame;
    const auto status = ui.RecvFrame(&frame);
    if (status != agent_hub::tests::WsRecvStatus::kFrame) {
      break;
    }
    const boost::json::object object = ParseObject(frame);
    const std::string type = StringField(object, "type");
    if (type == "managed_session") {
      EXPECT_EQ(StringField(object, "session_id"), session_id);
      saw_managed_session = true;
    } else if (type == "session_item") {
      EXPECT_EQ(StringField(object, "session_id"), session_id);
      const boost::json::value* item = object.if_contains("item");
      ASSERT_NE(item, nullptr);
      ASSERT_TRUE(item->is_object());
      EXPECT_GT(IntField(item->as_object(), "item_seq"), 0);
      saw_session_item = true;
    } else if (type == "session_delta") {
      EXPECT_EQ(StringField(object, "session_id"), session_id);
      EXPECT_FALSE(StringField(object, "delta").empty());
      saw_session_delta = true;
    }
  }
  EXPECT_TRUE(saw_managed_session);
  EXPECT_TRUE(saw_session_item);
  EXPECT_TRUE(saw_session_delta);
}

TEST_F(HubBlackBoxTest, ManagedTaskLaunchLinksSessionWorkspaceAndDetail) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/m3_repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string worktree_root = temp_dir_ + "/m3_worktrees";
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker(
      "success", {"--repo", "demo=" + repo_path, "--git-command", git_path,
                   "--worktree-root", worktree_root}));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));

  // Invalid managed target is rejected before a task is created.
  HttpResponse response;
  ASSERT_TRUE(CreateManagedTask(cookie, "Bad managed task", "work", "demo",
                                "machine-a", "missing-runtime", &response));
  EXPECT_EQ(response.status, 400u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "runtime_unavailable");
  boost::json::value tasks_snapshot;
  ASSERT_TRUE(GetApiJson(cookie, "/api/tasks", &tasks_snapshot));
  ASSERT_TRUE(tasks_snapshot.is_array());
  EXPECT_TRUE(tasks_snapshot.get_array().empty());

  ASSERT_TRUE(CreateManagedTask(cookie, "Managed task", "do the work",
                                "demo", "machine-a", "fake", &response));
  ASSERT_EQ(response.status, 200u)
      << response.body << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  const boost::json::object created = ParseObject(response.body);
  const boost::json::object task = ObjectField(created, "task");
  const boost::json::object session = ObjectField(created, "session");
  const std::int64_t task_id = IntField(task, "id");
  const std::string session_id = StringField(session, "session_id");
  ASSERT_GT(task_id, 0);
  ASSERT_FALSE(session_id.empty());
  EXPECT_EQ(StringField(task, "execution_mode"), "managed");
  const boost::json::object task_capabilities =
      ObjectField(task, "capabilities");
  EXPECT_TRUE(BoolField(task_capabilities, "can_prompt"));
  EXPECT_TRUE(BoolField(task_capabilities, "can_open_session"));
  EXPECT_TRUE(BoolField(task_capabilities, "workspace_files"));
  EXPECT_FALSE(BoolField(task_capabilities, "inbox_messages"));
  const std::string created_state = StringField(task, "state");
  EXPECT_TRUE(created_state == "running" || created_state == "done")
      << created_state;
  EXPECT_EQ(StringField(task, "owner_machine"), "machine-a");
  EXPECT_EQ(StringField(task, "owner_session"), session_id);
  const std::string expected_branch =
      "agent/machine-a-" + std::to_string(task_id);
  EXPECT_EQ(StringField(task, "branch"), expected_branch);
  const boost::json::object workspace = ObjectField(session, "workspace");
  const std::int64_t workspace_id = IntField(session, "workspace_id");
  EXPECT_GT(workspace_id, 0);
  EXPECT_EQ(StringField(workspace, "kind"), "git");
  EXPECT_EQ(StringField(workspace, "repo"), "demo");
  EXPECT_EQ(StringField(workspace, "base_ref"), "main");
  EXPECT_EQ(StringField(workspace, "branch"), expected_branch);
  const std::filesystem::path expected_worktree =
      std::filesystem::path(worktree_root) / "demo" /
      ("machine-a-w" + std::to_string(workspace_id));
  std::error_code ec;
  EXPECT_TRUE(std::filesystem::is_directory(expected_worktree, ec))
      << expected_worktree.string();
  EXPECT_TRUE(std::filesystem::exists(expected_worktree / "README.md", ec));

  boost::json::object detail;
  ASSERT_TRUE(WaitForTaskState(cookie, task_id, "done",
                               std::chrono::seconds(10), &detail))
      << ReadFileOrEmpty(worker_log_path_);
  EXPECT_EQ(StringField(detail, "title"), "Managed task");
  EXPECT_EQ(StringField(detail, "state"), "done");
  EXPECT_EQ(IntField(detail, "id"), task_id);
  const boost::json::object nested_task = ObjectField(detail, "task");
  EXPECT_EQ(IntField(nested_task, "id"), task_id);
  EXPECT_EQ(StringField(nested_task, "owner_session"), session_id);
  const boost::json::object detail_capabilities =
      ObjectField(detail, "capabilities");
  EXPECT_FALSE(BoolField(detail_capabilities, "can_cancel"));
  EXPECT_TRUE(BoolField(detail_capabilities, "can_prompt"));
  EXPECT_TRUE(BoolField(detail_capabilities, "workspace_git"));
  EXPECT_FALSE(BoolField(detail_capabilities, "inbox_messages"));
  EXPECT_TRUE(BoolField(detail_capabilities, "can_export_checkpoint"));
  const boost::json::object detail_session = ObjectField(detail, "session");
  EXPECT_EQ(StringField(detail_session, "session_id"), session_id);
  const boost::json::object detail_workspace =
      ObjectField(detail, "workspace");
  EXPECT_EQ(StringField(detail_workspace, "branch"), expected_branch);
  EXPECT_TRUE(detail.if_contains("gates") != nullptr &&
              detail.at("gates").is_array());
  EXPECT_TRUE(detail.if_contains("alerts") != nullptr &&
              detail.at("alerts").is_array());
  boost::json::object idle_session;
  ASSERT_TRUE(WaitForManagedSessionState(cookie, session_id, "idle",
                                         std::chrono::seconds(10),
                                         &idle_session));
  EXPECT_EQ(StringField(ObjectField(idle_session, "workspace"), "branch"),
            expected_branch);

  // The task snapshot exposes linked session and workspace state for the
  // board.
  ASSERT_TRUE(GetApiJson(cookie, "/api/tasks", &tasks_snapshot));
  ASSERT_TRUE(tasks_snapshot.is_array());
  ASSERT_EQ(tasks_snapshot.get_array().size(), 1u);
  const boost::json::object listed =
      tasks_snapshot.get_array().front().as_object();
  EXPECT_EQ(StringField(listed, "execution_mode"), "managed");
  EXPECT_EQ(StringField(listed, "owner_session"), session_id);
  EXPECT_EQ(StringField(listed, "session_state"), "idle");
  EXPECT_EQ(StringField(listed, "workspace_state"), "ready");

  // Default task creation without a mode stays on the CLI launch path.
  boost::json::object launch_body;
  launch_body["title"] = "Launch task";
  launch_body["goal"] = "launch work";
  launch_body["repo"] = "demo";
  launch_body["base_ref"] = "main";
  launch_body["required_capabilities"] = boost::json::array();
  boost::json::array launch_scopes;
  launch_scopes.push_back("src/**");
  launch_body["path_scope"] = std::move(launch_scopes);
  ASSERT_TRUE(PostApi(cookie, "/api/tasks", protocol::SerializeJson(launch_body),
                      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object launch_task =
      ObjectField(ParseObject(response.body), "task");
  EXPECT_EQ(StringField(launch_task, "execution_mode"), "launch");
  EXPECT_EQ(StringField(launch_task, "state"), "pending");
  EXPECT_EQ(StringField(launch_task, "owner_session"), "");
  const boost::json::object launch_capabilities =
      ObjectField(launch_task, "capabilities");
  EXPECT_TRUE(BoolField(launch_capabilities, "can_cancel"));
  EXPECT_FALSE(BoolField(launch_capabilities, "can_prompt"));
  EXPECT_FALSE(BoolField(launch_capabilities, "workspace_files"));
  EXPECT_FALSE(BoolField(launch_capabilities, "inbox_messages"));

  // Unknown task detail returns a structured 404.
  ASSERT_TRUE(GetApi(cookie, "/api/tasks/999999", &response));
  EXPECT_EQ(response.status, 404u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"), "task_not_found");
}

TEST_F(HubBlackBoxTest, ManagedTaskPermissionGateApprovalAndCancellation) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/m3_gate_repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));
  const std::string worktree_root = temp_dir_ + "/m3_gate_worktrees";
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartManagedWorker(
      "permission", {"--repo", "demo=" + repo_path, "--git-command", git_path,
                      "--worktree-root", worktree_root}));
  ASSERT_TRUE(WaitForWorkerIngestReady(
      worker_ingest_port_, std::chrono::seconds(10)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr));

  HttpResponse response;
  ASSERT_TRUE(CreateManagedTask(cookie, "Gate task", "ask permission",
                                "demo", "machine-a", "fake", &response));
  ASSERT_EQ(response.status, 200u)
      << response.body << "\n"
      << ReadFileOrEmpty(worker_log_path_);
  const boost::json::object created = ParseObject(response.body);
  const std::int64_t task_id = IntField(ObjectField(created, "task"), "id");
  const std::string session_id =
      StringField(ObjectField(created, "session"), "session_id");

  boost::json::object waiting_detail;
  ASSERT_TRUE(WaitForTaskState(cookie, task_id, "waiting_gate",
                              std::chrono::seconds(10), &waiting_detail))
      << ReadFileOrEmpty(worker_log_path_);
  const boost::json::value* gates_value = waiting_detail.if_contains("gates");
  ASSERT_NE(gates_value, nullptr);
  ASSERT_TRUE(gates_value->is_array());
  std::int64_t gate_id = 0;
  for (const boost::json::value& item : gates_value->get_array()) {
    if (!item.is_object()) {
      continue;
    }
    const boost::json::object& gate = item.as_object();
    if (StringFieldOrEmpty(gate, "state") == "pending" &&
        IntField(gate, "task_id") == 0 &&
        StringFieldOrEmpty(gate, "session_id") == session_id) {
      gate_id = IntField(gate, "id");
      break;
    }
  }
  ASSERT_GT(gate_id, 0);
  boost::json::value gates_snapshot;
  ASSERT_TRUE(GetApiJson(cookie, "/api/gates", &gates_snapshot));
  ASSERT_TRUE(gates_snapshot.is_array());
  bool found_in_snapshot = false;
  for (const boost::json::value& item : gates_snapshot.get_array()) {
    if (item.is_object() && IntField(item.as_object(), "id") == gate_id) {
      found_in_snapshot = true;
      break;
    }
  }
  EXPECT_TRUE(found_in_snapshot);
  boost::json::object waiting_session;
  ASSERT_TRUE(WaitForManagedSessionState(cookie, session_id, "waiting_gate",
                                         std::chrono::seconds(10),
                                         &waiting_session));

  ASSERT_TRUE(PostApi(cookie, "/api/gates/" + std::to_string(gate_id) +
                                  "/approve", "{}", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  boost::json::object done_detail;
  ASSERT_TRUE(WaitForTaskState(cookie, task_id, "done",
                               std::chrono::seconds(10), &done_detail))
      << ReadFileOrEmpty(worker_log_path_);
  ASSERT_TRUE(WaitForManagedSessionState(cookie, session_id, "idle",
                                         std::chrono::seconds(10), nullptr));
  bool approved = false;
  for (const boost::json::value& item : done_detail.at("gates").get_array()) {
    if (item.is_object() && IntField(item.as_object(), "id") == gate_id) {
      approved = StringFieldOrEmpty(item.as_object(), "state") == "approved";
    }
  }
  EXPECT_TRUE(approved);

  // Cancelling a managed task while it waits on a gate denies that gate.
  ASSERT_TRUE(CreateManagedTask(cookie, "Cancel gate task", "ask permission",
                                "demo", "machine-a", "fake", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object cancel_created = ParseObject(response.body);
  const std::int64_t cancel_task_id =
      IntField(ObjectField(cancel_created, "task"), "id");
  const std::string cancel_session_id =
      StringField(ObjectField(cancel_created, "session"), "session_id");
  boost::json::object cancel_waiting;
  ASSERT_TRUE(WaitForTaskState(cookie, cancel_task_id, "waiting_gate",
                               std::chrono::seconds(10), &cancel_waiting))
      << ReadFileOrEmpty(worker_log_path_);
  std::int64_t cancel_gate_id = 0;
  for (const boost::json::value& item :
       cancel_waiting.at("gates").get_array()) {
    if (item.is_object() &&
        StringFieldOrEmpty(item.as_object(), "state") == "pending" &&
        StringFieldOrEmpty(item.as_object(), "session_id") ==
            cancel_session_id) {
      cancel_gate_id = IntField(item.as_object(), "id");
    }
  }
  ASSERT_GT(cancel_gate_id, 0);
  ASSERT_TRUE(PostApi(cookie, "/api/tasks/" +
                                  std::to_string(cancel_task_id) + "/cancel",
                      "", &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  EXPECT_EQ(StringField(ObjectField(ParseObject(response.body), "task"),
                        "state"),
            "cancelled");
  boost::json::object cancelled_detail;
  ASSERT_TRUE(WaitForTaskState(cookie, cancel_task_id, "cancelled",
                               std::chrono::seconds(5), &cancelled_detail));
  bool denied_by_cancel = false;
  for (const boost::json::value& item :
       cancelled_detail.at("gates").get_array()) {
    if (item.is_object() &&
        IntField(item.as_object(), "id") == cancel_gate_id) {
      denied_by_cancel =
          StringFieldOrEmpty(item.as_object(), "state") == "denied" &&
          StringFieldOrEmpty(item.as_object(), "decided_by") ==
              "task_cancelled";
    }
  }
  EXPECT_TRUE(denied_by_cancel);
}

TEST_F(HubBlackBoxTest, ManagedTaskRuntimeOutcomeAndCloseLinkage) {
  if (agent_hub::tests::g_node_bin.empty() ||
      agent_hub::tests::g_fake_acp_agent.empty()) {
    GTEST_SKIP() << "node and fake ACP agent are required";
  }
  const std::string git_path = FindExecutableOnPath("git");
  ASSERT_FALSE(git_path.empty());
  const std::string repo_path = temp_dir_ + "/m3_outcome_repo";
  ASSERT_TRUE(InitGitRepo(git_path, repo_path));

  // Runtime error marks the linked task failed.
  {
    const std::string worktree_root = temp_dir_ + "/m3_error_worktrees";
    ASSERT_TRUE(StartManagedWorker(
        "error", {"--repo", "demo=" + repo_path, "--git-command", git_path,
                   "--worktree-root", worktree_root}));
    ASSERT_TRUE(WaitForWorkerIngestReady(
        worker_ingest_port_, std::chrono::seconds(10)));
    const std::string cookie = LoginCookie();
    ASSERT_FALSE(cookie.empty());
    ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                     std::chrono::seconds(10), nullptr));
    HttpResponse response;
    ASSERT_TRUE(CreateManagedTask(cookie, "Error task", "fail", "demo",
                                  "machine-a", "fake", &response));
    ASSERT_EQ(response.status, 200u) << response.body;
    const boost::json::object created = ParseObject(response.body);
    const std::int64_t task_id = IntField(ObjectField(created, "task"), "id");
    const std::string session_id =
        StringField(ObjectField(created, "session"), "session_id");
    boost::json::object detail;
    ASSERT_TRUE(WaitForTaskState(cookie, task_id, "failed",
                                 std::chrono::seconds(10), &detail))
        << ReadFileOrEmpty(worker_log_path_);
    EXPECT_EQ(StringField(detail, "state"), "failed");
    ASSERT_TRUE(WaitForManagedSessionState(cookie, session_id, "idle",
                                           std::chrono::seconds(10),
                                           nullptr));
  }

  // Stopping the worker process between phases resets the fixture cleanly.
  const int exit_code = worker_process_.Stop(false);
  (void)exit_code;

  // Closing a session marks its active linked task cancelled.
  {
    const std::string worktree_root = temp_dir_ + "/m3_slow_worktrees";
    ASSERT_TRUE(StartManagedWorker(
        "slow", {"--repo", "demo=" + repo_path, "--git-command", git_path,
                  "--worktree-root", worktree_root}));
    ASSERT_TRUE(WaitForWorkerIngestReady(
        worker_ingest_port_, std::chrono::seconds(10)));
    const std::string cookie = LoginCookie();
    ASSERT_FALSE(cookie.empty());
    ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                     std::chrono::seconds(10), nullptr));
    HttpResponse response;
    ASSERT_TRUE(CreateManagedTask(cookie, "Slow task", "keep running",
                                  "demo", "machine-a", "fake", &response));
    ASSERT_EQ(response.status, 200u) << response.body;
    const boost::json::object created = ParseObject(response.body);
    const std::int64_t task_id = IntField(ObjectField(created, "task"), "id");
    const std::string session_id =
        StringField(ObjectField(created, "session"), "session_id");
    ASSERT_TRUE(WaitForTaskState(cookie, task_id, "running",
                                 std::chrono::seconds(10), nullptr));

    // Cancelling an actively running managed task cancels its session turn.
    ASSERT_TRUE(CreateManagedTask(cookie, "Cancel running task",
                                  "cancel the turn", "demo", "machine-a",
                                  "fake", &response));
    ASSERT_EQ(response.status, 200u) << response.body;
    const boost::json::object cancel_created = ParseObject(response.body);
    const std::int64_t cancel_task_id =
        IntField(ObjectField(cancel_created, "task"), "id");
    const std::string cancel_session_id =
        StringField(ObjectField(cancel_created, "session"), "session_id");
    ASSERT_TRUE(WaitForTaskState(cookie, cancel_task_id, "running",
                                 std::chrono::seconds(10), nullptr));
    ASSERT_TRUE(PostApi(cookie, "/api/tasks/" +
                                    std::to_string(cancel_task_id) + "/cancel",
                        "", &response));
    ASSERT_EQ(response.status, 200u) << response.body;
    EXPECT_EQ(StringField(ObjectField(ParseObject(response.body), "task"),
                          "state"),
              "cancelled");
    boost::json::object cancelled_session;
    ASSERT_TRUE(WaitForManagedSessionState(
        cookie, cancel_session_id, "idle", std::chrono::seconds(10),
        &cancelled_session))
        << ReadFileOrEmpty(worker_log_path_);
    bool saw_cancelled_turn = false;
    const boost::json::value* turns = cancelled_session.if_contains("turns");
    if (turns != nullptr && turns->is_array()) {
      for (const boost::json::value& item : turns->get_array()) {
        if (item.is_object() &&
            StringFieldOrEmpty(item.as_object(), "stop_reason") ==
                "cancelled") {
          saw_cancelled_turn = true;
        }
      }
    }
    EXPECT_TRUE(saw_cancelled_turn);
    boost::json::object cancel_detail;
    ASSERT_TRUE(WaitForTaskState(cookie, cancel_task_id, "cancelled",
                                 std::chrono::seconds(5), &cancel_detail));

    ASSERT_TRUE(PostApi(cookie, "/api/managed-sessions/" + session_id +
                                    "/close", "{}", &response));
    ASSERT_EQ(response.status, 200u) << response.body;
    EXPECT_EQ(StringField(ObjectField(ParseObject(response.body), "session"),
                          "state"),
              "closed");
    boost::json::object detail;
    ASSERT_TRUE(WaitForTaskState(cookie, task_id, "cancelled",
                                 std::chrono::seconds(5), &detail));
    EXPECT_EQ(StringField(detail, "state"), "cancelled");
  }
}

TEST_F(HubBlackBoxTest, PiWebHistoryListsAndReadsLazily) {
  const std::string piweb_dir = temp_dir_ + "/piweb";
  const std::string sessions_dir = piweb_dir + "/sessions/proj-a";
  std::error_code ec;
  std::filesystem::create_directories(sessions_dir, ec);
  ASSERT_FALSE(ec) << ec.message();
  const std::string id_one = "01a00000-0000-7000-8000-000000000001";
  const std::string id_two = "01a00000-0000-7000-8000-000000000002";
  const std::string id_outside = "01a00000-0000-7000-8000-000000000003";
  const std::string file_one =
      sessions_dir + "/2026-12-01T00-00-00-000Z_" + id_one + ".jsonl";
  const std::string file_two =
      sessions_dir + "/2026-11-01T00-00-00-000Z_" + id_two + ".jsonl";
  const std::string outside_file = temp_dir_ + "/outside.jsonl";
  const std::string file_one_content = R"JSON({"type":"session","version":3,"id":"01a00000-0000-7000-8000-000000000001","timestamp":"2026-12-01T00:00:00.000Z","cwd":"C:\\work\\proj-a"}
{"type":"model_change","id":"m1","parentId":null,"timestamp":"2026-12-01T00:00:00.100Z","provider":"p","modelId":"m"}
{"type":"message","id":"e1","parentId":"m1","timestamp":"2026-12-01T00:00:01.000Z","message":{"role":"user","content":[{"type":"text","text":"hello one"}]}}
{"type":"message","id":"e2","parentId":"e1","timestamp":"2026-12-01T00:00:02.000Z","message":{"role":"assistant","content":[{"type":"thinking","thinking":"think one"},{"type":"text","text":"answer one"},{"type":"toolCall","id":"call-1","name":"read","arguments":{"path":"a.txt"}}]}}
{"type":"message","id":"e3","parentId":"e2","timestamp":"2026-12-01T00:00:03.000Z","message":{"role":"toolResult","toolCallId":"call-1","toolName":"read","content":[{"type":"text","text":"file body"}],"isError":false}}
{"type":"message","id":"e4","parentId":"e3","timestamp":"2026-12-01T00:00:04.000Z","message":{"role":"user","content":[{"type":"text","text":"hello two"}]}}
)JSON";
  auto write_file = [](const std::string& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary);
    if (!out.good()) {
      ADD_FAILURE() << "failed to open " << path;
      return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    return out.good();
  };
  ASSERT_TRUE(write_file(file_one, file_one_content));
  ASSERT_TRUE(write_file(outside_file, file_one_content));
  const std::string large_text(20000, 'x');
  const std::string multibyte_char = "\xE6\xB1\x89";
  std::string multibyte_preview;
  for (int i = 0; i < 200; ++i) {
    multibyte_preview += multibyte_char;
  }
  boost::json::object two_session;
  two_session["type"] = "session";
  two_session["version"] = 3;
  two_session["id"] = id_two;
  two_session["timestamp"] = "2026-11-01T00:00:00.000Z";
  two_session["cwd"] = "/home/u/proj-b";
  boost::json::object two_user;
  two_user["type"] = "message";
  two_user["id"] = "f1";
  two_user["timestamp"] = "2026-11-01T00:00:01.000Z";
  boost::json::object two_user_message;
  two_user_message["role"] = "user";
  boost::json::array two_user_content;
  boost::json::object two_user_text;
  two_user_text["type"] = "text";
  two_user_text["text"] = "other one";
  two_user_content.push_back(std::move(two_user_text));
  two_user_message["content"] = std::move(two_user_content);
  two_user["message"] = std::move(two_user_message);
  boost::json::object two_assistant;
  two_assistant["type"] = "message";
  two_assistant["id"] = "f2";
  two_assistant["timestamp"] = "2026-11-01T00:00:02.000Z";
  boost::json::object two_assistant_message;
  two_assistant_message["role"] = "assistant";
  boost::json::array two_assistant_content;
  boost::json::object two_assistant_text;
  two_assistant_text["type"] = "text";
  two_assistant_text["text"] = large_text;
  two_assistant_content.push_back(std::move(two_assistant_text));
  two_assistant_message["content"] = std::move(two_assistant_content);
  two_assistant["message"] = std::move(two_assistant_message);
  const std::string file_two_content =
      protocol::SerializeJson(two_session) + "\n" +
      protocol::SerializeJson(two_user) + "\n" +
      protocol::SerializeJson(two_assistant) + "\n";
  ASSERT_TRUE(write_file(file_two, file_two_content));

  boost::json::object entries;
  auto add_entry = [&](const std::string& file_path, const std::string& id,
                       const std::string& cwd, const std::string& first,
                       int count, const std::string& created,
                       const std::string& modified, const std::string& name) {
    boost::json::object info;
    info["path"] = file_path;
    info["id"] = id;
    info["cwd"] = cwd;
    info["firstMessage"] = first;
    info["messageCount"] = count;
    info["created"] = created;
    info["modified"] = modified;
    if (!name.empty()) {
      info["name"] = name;
    }
    boost::json::object entry;
    boost::json::object fp;
    fp["size"] = 1;
    fp["mtimeMs"] = 1;
    entry["fp"] = std::move(fp);
    entry["info"] = std::move(info);
    entry["resume"] = boost::json::object{};
    entries[file_path] = std::move(entry);
  };
  add_entry(file_one, id_one, "C:/work/proj-a", "hello one\npreview line",
            4, "2026-12-01T00:00:00.000Z", "2026-12-02T00:00:00.000Z",
            "Fix bug");
  add_entry(file_two, id_two, "/home/u/proj-b", multibyte_preview, 2,
            "2026-11-01T00:00:00.000Z", "2026-11-02T00:00:00.000Z", "");
  add_entry(outside_file, id_outside, "/outside", "escaped", 1,
            "2026-11-01T00:00:00.000Z", "2026-12-03T00:00:00.000Z",
            "Outside");
  boost::json::object index;
  index["version"] = 1;
  index["entries"] = std::move(entries);
  ASSERT_TRUE(write_file(piweb_dir + "/pi-web-session-index.json",
                         protocol::SerializeJson(index)));

  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartWorker("run", {"--pi-web-dir", piweb_dir}));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);

  HttpResponse response;
  ASSERT_TRUE(GetApi(
      cookie,
      "/api/history/sessions?machine_id=machine-a&offset=0&limit=1",
      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object first_page = ParseObject(response.body);
  EXPECT_TRUE(BoolField(first_page, "ok"));
  EXPECT_EQ(StringField(first_page, "machine_id"), "machine-a");
  EXPECT_EQ(IntField(first_page, "offset"), 0);
  EXPECT_EQ(IntField(first_page, "limit"), 1);
  EXPECT_EQ(IntField(first_page, "total"), 2);
  EXPECT_TRUE(BoolField(first_page, "has_more"));
  const boost::json::array first_sessions = ArrayField(first_page, "sessions");
  ASSERT_EQ(first_sessions.size(), 1u);
  const boost::json::object first_session = first_sessions[0].as_object();
  EXPECT_EQ(StringField(first_session, "session_id"), id_one);
  EXPECT_EQ(StringField(first_session, "title"), "Fix bug");
  EXPECT_EQ(StringField(first_session, "preview"), "hello one preview line");
  EXPECT_EQ(StringField(first_session, "working_dir"), "C:/work/proj-a");
  EXPECT_EQ(IntField(first_session, "message_count"), 4);
  EXPECT_GT(IntField(first_session, "created_at_ms"), 0);
  EXPECT_GT(IntField(first_session, "modified_at_ms"),
            IntField(first_session, "created_at_ms"));
  EXPECT_EQ(response.body.find(temp_dir_), std::string::npos);

  ASSERT_TRUE(GetApi(
      cookie,
      "/api/history/sessions?machine_id=machine-a&offset=1&limit=1",
      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object second_page = ParseObject(response.body);
  EXPECT_EQ(IntField(second_page, "total"), 2);
  EXPECT_FALSE(BoolField(second_page, "has_more"));
  const boost::json::array second_sessions =
      ArrayField(second_page, "sessions");
  ASSERT_EQ(second_sessions.size(), 1u);
  const boost::json::object second_session = second_sessions[0].as_object();
  EXPECT_EQ(StringField(second_session, "session_id"), id_two);
  EXPECT_EQ(StringField(second_session, "title"),
            multibyte_preview.substr(0, 159));
  EXPECT_EQ(StringField(second_session, "preview"),
            multibyte_preview.substr(0, 510));
  EXPECT_EQ(response.body.find("\xEF\xBF\xBD"), std::string::npos);

  ASSERT_TRUE(GetApi(
      cookie,
      "/api/history/sessions/" + id_one +
          "/messages?machine_id=machine-a&limit=2",
      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object latest = ParseObject(response.body);
  EXPECT_TRUE(BoolField(latest, "ok"));
  EXPECT_EQ(StringField(latest, "session_id"), id_one);
  EXPECT_EQ(StringField(latest, "title"), "Fix bug");
  EXPECT_EQ(IntField(latest, "message_count"), 4);
  EXPECT_TRUE(BoolField(latest, "has_more"));
  const std::int64_t next_offset = IntField(latest, "next_before_offset");
  EXPECT_GT(next_offset, 0);
  const boost::json::array latest_messages = ArrayField(latest, "messages");
  ASSERT_EQ(latest_messages.size(), 2u);
  const boost::json::object latest_tool = latest_messages[0].as_object();
  const boost::json::object latest_user = latest_messages[1].as_object();
  EXPECT_EQ(StringField(latest_tool, "role"), "tool");
  EXPECT_EQ(StringField(latest_tool, "tool_name"), "read");
  EXPECT_EQ(StringField(latest_tool, "tool_call_id"), "call-1");
  EXPECT_EQ(StringField(latest_tool, "text"), "file body");
  EXPECT_EQ(StringField(latest_user, "role"), "user");
  EXPECT_EQ(StringField(latest_user, "text"), "hello two");
  EXPECT_GT(IntField(latest_user, "timestamp_ms"), 0);

  ASSERT_TRUE(GetApi(
      cookie,
      "/api/history/sessions/" + id_one +
          "/messages?machine_id=machine-a&limit=2&before_offset=" +
          std::to_string(next_offset),
      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object older = ParseObject(response.body);
  EXPECT_FALSE(BoolField(older, "has_more"));
  EXPECT_EQ(IntField(older, "next_before_offset"), 0);
  const boost::json::array older_messages = ArrayField(older, "messages");
  ASSERT_EQ(older_messages.size(), 2u);
  const boost::json::object older_user = older_messages[0].as_object();
  const boost::json::object older_assistant = older_messages[1].as_object();
  EXPECT_EQ(StringField(older_user, "role"), "user");
  EXPECT_EQ(StringField(older_user, "text"), "hello one");
  EXPECT_EQ(StringField(older_assistant, "role"), "assistant");
  EXPECT_EQ(StringField(older_assistant, "thinking"), "think one");
  const std::string assistant_text =
      StringField(older_assistant, "text");
  EXPECT_NE(assistant_text.find("answer one"), std::string::npos);
  EXPECT_NE(assistant_text.find("[tool_call] read"), std::string::npos);
  EXPECT_NE(assistant_text.find("call-1"), std::string::npos);

  ASSERT_TRUE(GetApi(
      cookie,
      "/api/history/sessions/" + id_two +
          "/messages?machine_id=machine-a&limit=10",
      &response));
  ASSERT_EQ(response.status, 200u) << response.body;
  const boost::json::object large_result = ParseObject(response.body);
  EXPECT_FALSE(BoolField(large_result, "has_more"));
  const boost::json::array large_messages =
      ArrayField(large_result, "messages");
  ASSERT_EQ(large_messages.size(), 2u);
  const boost::json::object large_assistant =
      large_messages[1].as_object();
  EXPECT_TRUE(BoolField(large_assistant, "truncated"));
  const std::string bounded_text =
      StringField(large_assistant, "text");
  EXPECT_LE(bounded_text.size(), protocol::kMaxPiWebHistoryTextBytes);
  EXPECT_NE(bounded_text.find("[truncated]"), std::string::npos);

  HttpResponse compressed;
  ASSERT_TRUE(HubRequest(
      port_, "GET",
      "/api/history/sessions/" + id_two +
          "/messages?machine_id=machine-a&limit=10",
      "",
      {{"Cookie", "agent_hub_session=" + cookie},
       {"Accept-Encoding", "gzip"}},
      &compressed));
  EXPECT_EQ(compressed.status, 200u);
  EXPECT_EQ(compressed.content_encoding, "gzip");
  EXPECT_EQ(compressed.vary, "Accept-Encoding");
  EXPECT_LT(compressed.body.size(), response.body.size());
  ASSERT_GE(compressed.body.size(), 2u);
  EXPECT_EQ(static_cast<unsigned char>(compressed.body[0]), 0x1fu);
  EXPECT_EQ(static_cast<unsigned char>(compressed.body[1]), 0x8bu);

  ASSERT_TRUE(GetApi(cookie,
                     "/api/history/sessions?machine_id=machine-a&limit=201",
                     &response));
  EXPECT_EQ(response.status, 400u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "invalid_query");
  ASSERT_TRUE(GetApi(cookie, "/api/history/sessions", &response));
  EXPECT_EQ(response.status, 400u);
  ASSERT_TRUE(GetApi(cookie,
                     "/api/history/sessions/" + id_one +
                         "/messages?machine_id=machine-a&before_offset=-1",
                     &response));
  EXPECT_EQ(response.status, 400u);
  ASSERT_TRUE(GetApi(
      cookie,
      "/api/history/sessions/01a00000-0000-7000-8000-000000000099/"
      "messages?machine_id=machine-a",
      &response));
  EXPECT_EQ(response.status, 404u);
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "history_not_found");
}

TEST_F(HubBlackBoxTest, PiWebHistoryUnavailableWithoutConfig) {
  const std::string cookie = LoginCookie();
  ASSERT_FALSE(cookie.empty());
  ASSERT_TRUE(StartWorker("run"));
  ASSERT_TRUE(WaitForWorkerIngestReady(worker_ingest_port_,
                                       std::chrono::seconds(5)));
  ASSERT_TRUE(WaitForOnlineMachine(cookie, "machine-a",
                                   std::chrono::seconds(10), nullptr))
      << ReadFileOrEmpty(worker_log_path_);
  HttpResponse response;
  ASSERT_TRUE(GetApi(
      cookie, "/api/history/sessions?machine_id=machine-a", &response));
  EXPECT_EQ(response.status, 503u) << response.body;
  EXPECT_EQ(StringField(ParseObject(response.body), "error"),
            "history_unavailable");
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<char*> gtest_argv;
  gtest_argv.push_back(argc > 0 ? argv[0]
                                : const_cast<char*>("agent_hub_blackbox_test"));
  constexpr std::string_view kHubBinPrefix = "--hub-bin=";
  constexpr std::string_view kWorkerBinPrefix = "--worker-bin=";
  constexpr std::string_view kNodeBinPrefix = "--node-bin=";
  constexpr std::string_view kFakeAcpPrefix = "--fake-acp=";
  for (int i = 1; i < argc; ++i) {
    const std::string_view argument = argv[i];
    if (argument.starts_with(kHubBinPrefix)) {
      agent_hub::tests::g_hub_bin =
          std::string(argument.substr(kHubBinPrefix.size()));
    } else if (argument.starts_with(kWorkerBinPrefix)) {
      agent_hub::tests::g_worker_bin =
          std::string(argument.substr(kWorkerBinPrefix.size()));
    } else if (argument.starts_with(kNodeBinPrefix)) {
      agent_hub::tests::g_node_bin =
          std::string(argument.substr(kNodeBinPrefix.size()));
    } else if (argument.starts_with(kFakeAcpPrefix)) {
      agent_hub::tests::g_fake_acp_agent =
          std::string(argument.substr(kFakeAcpPrefix.size()));
    } else {
      gtest_argv.push_back(argv[i]);
    }
  }
  int gtest_argc = static_cast<int>(gtest_argv.size());
  testing::InitGoogleTest(&gtest_argc, gtest_argv.data());
  return RUN_ALL_TESTS();
}
