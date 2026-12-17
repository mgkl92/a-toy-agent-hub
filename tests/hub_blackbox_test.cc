#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/json.hpp>

#include "common/crypto.h"
#include "common/version.h"
#include "protocol/messages.h"
#include "support.h"

namespace {

using agent_hub::tests::ChildProcess;
using agent_hub::tests::HttpRequest;
using agent_hub::tests::HttpResponse;
using agent_hub::tests::PickFreePort;
using agent_hub::tests::ReadFileOrEmpty;
using agent_hub::tests::WaitForHealth;
using agent_hub::tests::WsClient;
namespace protocol = agent_hub::protocol;

constexpr char kOperatorToken[] = "test-operator-token";
constexpr char kWorkerTokenA[] = "worker-token-a";
constexpr char kWorkerTokenB[] = "worker-token-b";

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

std::string MakeHello(const std::string& machine_id, int protocol_version = 1,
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
  capabilities.push_back("os:linux");
  capabilities.push_back("shell:bash");
  object["capabilities"] = std::move(capabilities);
  if (!correlation_id.empty()) {
    object["correlation_id"] = correlation_id;
  }
  return protocol::SerializeJson(object);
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

class HubBlackBoxTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_FALSE(agent_hub::tests::g_hub_bin.empty())
        << "pass --hub-bin=PATH (done by CTest)";
    temp_dir_ = CreateTempDir();
    ASSERT_FALSE(temp_dir_.empty());
    db_path_ = temp_dir_ + "/hub.sqlite3";
    log_path_ = temp_dir_ + "/hub.log";
    port_ = PickFreePort();
    ASSERT_NE(port_, 0);
    std::string error;
    ASSERT_TRUE(StartHub(port_, &error)) << error;
  }

  void TearDown() override {
    process_.Stop(false);
    std::error_code ec;
    std::filesystem::remove_all(temp_dir_, ec);
  }

  bool StartHub(std::uint16_t port, std::string* error,
                std::string_view worker_token_a = kWorkerTokenA) {
    const std::vector<std::string> args = {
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
    if (!process_.Start(args, log_path_)) {
      *error = "failed to spawn hub";
      return false;
    }
    if (!WaitForHealth(port, std::chrono::seconds(10))) {
      *error = "hub did not become healthy:\n" +
               ReadFileOrEmpty(log_path_);
      return false;
    }
    return true;
  }

  std::string LoginCookie() {
    HttpResponse response;
    if (!HttpRequest(port_, "POST", "/api/login",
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
    return HttpRequest(port_, "GET", target, "",
                       {{"Cookie", "agent_hub_session=" + cookie}}, response);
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

  ChildProcess process_;
  std::string temp_dir_;
  std::string db_path_;
  std::string log_path_;
  std::uint16_t port_ = 0;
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
  EXPECT_NE(response.body.find("Agent Hub"), std::string::npos);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/app.js", "", {}, &response));
  EXPECT_EQ(response.status, 200u);
  EXPECT_NE(response.body.find("connectWebSocket"), std::string::npos);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/app.css", "", {}, &response));
  EXPECT_EQ(response.status, 200u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/api/machines", "", {}, &response));
  EXPECT_EQ(response.status, 401u);

  ASSERT_TRUE(HttpRequest(port_, "GET", "/no-such-route", "", {}, &response));
  EXPECT_EQ(response.status, 404u);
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
  EXPECT_EQ(IntField(welcome, "protocol_version"), 1);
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

TEST_F(HubBlackBoxTest, CorrelationIdsAreEchoed) {
  WsClient worker;
  ASSERT_TRUE(ConnectWorker(&worker, kWorkerTokenA));
  ASSERT_TRUE(worker.Send(MakeHello("machine-a", 1, "hello-1")));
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

}  // namespace

int main(int argc, char** argv) {
  std::vector<char*> gtest_argv;
  gtest_argv.push_back(argc > 0 ? argv[0]
                                : const_cast<char*>("agent_hub_blackbox_test"));
  constexpr std::string_view kHubBinPrefix = "--hub-bin=";
  for (int i = 1; i < argc; ++i) {
    const std::string_view argument = argv[i];
    if (argument.starts_with(kHubBinPrefix)) {
      agent_hub::tests::g_hub_bin =
          std::string(argument.substr(kHubBinPrefix.size()));
    } else {
      gtest_argv.push_back(argv[i]);
    }
  }
  int gtest_argc = static_cast<int>(gtest_argv.size());
  testing::InitGoogleTest(&gtest_argc, gtest_argv.data());
  return RUN_ALL_TESTS();
}
