#include "protocol/messages.h"

#include <boost/json.hpp>
#include <boost/system/error_code.hpp>

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agent_hub::protocol {
namespace {

using JsonResult = common::Result<boost::json::value>;

common::Result<std::string> GetStringField(const boost::json::object& object,
                                           std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return common::Result<std::string>::Failure("missing string field: " +
                                                std::string(key));
  }
  if (!value->is_string()) {
    return common::Result<std::string>::Failure("field is not a string: " +
                                                std::string(key));
  }
  return common::Result<std::string>::Success(
      std::string(value->as_string()));
}

common::Result<std::string> GetOptionalStringField(
    const boost::json::object& object, std::string_view key) {
  if (object.if_contains(key) == nullptr) {
    return common::Result<std::string>::Success({});
  }
  return GetStringField(object, key);
}

common::Result<std::int64_t> GetInt64Field(
    const boost::json::object& object, std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return common::Result<std::int64_t>::Failure("missing integer field: " +
                                                 std::string(key));
  }
  if (value->is_int64()) {
    return common::Result<std::int64_t>::Success(value->get_int64());
  }
  if (value->is_uint64() &&
      value->get_uint64() <=
          static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return common::Result<std::int64_t>::Success(
        static_cast<std::int64_t>(value->get_uint64()));
  }
  return common::Result<std::int64_t>::Failure("field is not an integer: " +
                                               std::string(key));
}

common::Result<std::vector<std::string>> GetCapabilities(
    const boost::json::object& object) {
  std::vector<std::string> capabilities;
  const boost::json::value* value = object.if_contains("capabilities");
  if (value == nullptr) {
    return common::Result<std::vector<std::string>>::Success(
        std::move(capabilities));
  }
  if (!value->is_array()) {
    return common::Result<std::vector<std::string>>::Failure(
        "field is not an array: capabilities");
  }
  for (const boost::json::value& item : value->get_array()) {
    if (!item.is_string()) {
      return common::Result<std::vector<std::string>>::Failure(
          "capabilities entries must be strings");
    }
    capabilities.emplace_back(item.as_string());
  }
  return common::Result<std::vector<std::string>>::Success(
      std::move(capabilities));
}

void SetCorrelationId(boost::json::object* object,
                      std::string_view correlation_id) {
  if (!correlation_id.empty()) {
    (*object)[kCorrelationIdField] = correlation_id;
  }
}

}  // namespace

common::Result<boost::json::value> ParseJson(std::string_view text) {
  boost::system::error_code ec;
  boost::json::value parsed = boost::json::parse(text, ec);
  if (ec) {
    return JsonResult::Failure("invalid JSON: " + ec.message());
  }
  return JsonResult::Success(std::move(parsed));
}

std::string SerializeJson(const boost::json::value& value) {
  return boost::json::serialize(value);
}

common::Result<std::string_view> GetMessageType(
    const boost::json::value& message) {
  if (!message.is_object()) {
    return common::Result<std::string_view>::Failure(
        "message must be a JSON object");
  }
  const boost::json::object& object = message.get_object();
  const boost::json::value* value = object.if_contains("type");
  if (value == nullptr || !value->is_string()) {
    return common::Result<std::string_view>::Failure(
        "message requires a string \"type\" field");
  }
  std::string_view text = value->as_string();
  if (text.empty()) {
    return common::Result<std::string_view>::Failure(
        "message \"type\" must not be empty");
  }
  return common::Result<std::string_view>::Success(text);
}

common::Result<std::string> GetCorrelationId(
    const boost::json::object& message) {
  return GetOptionalStringField(message, kCorrelationIdField);
}

common::Result<Hello> ParseHello(const boost::json::object& message) {
  Hello parsed;
  auto version = GetInt64Field(message, "protocol_version");
  if (!version.ok()) {
    return common::Result<Hello>::Failure(version.error());
  }
  if (version.value() < 0 || version.value() > 1000000) {
    return common::Result<Hello>::Failure("protocol_version out of range");
  }
  parsed.protocol_version = static_cast<int>(version.value());

  auto machine_id = GetStringField(message, "machine_id");
  if (!machine_id.ok()) {
    return common::Result<Hello>::Failure(machine_id.error());
  }
  if (machine_id.value().empty()) {
    return common::Result<Hello>::Failure("machine_id must not be empty");
  }
  parsed.machine_id = std::move(machine_id).TakeValue();

  auto hostname = GetOptionalStringField(message, "hostname");
  if (!hostname.ok()) {
    return common::Result<Hello>::Failure(hostname.error());
  }
  parsed.hostname = std::move(hostname).TakeValue();
  auto os = GetOptionalStringField(message, "os");
  if (!os.ok()) {
    return common::Result<Hello>::Failure(os.error());
  }
  parsed.os = std::move(os).TakeValue();
  auto arch = GetOptionalStringField(message, "arch");
  if (!arch.ok()) {
    return common::Result<Hello>::Failure(arch.error());
  }
  parsed.arch = std::move(arch).TakeValue();
  auto worker_version = GetOptionalStringField(message, "worker_version");
  if (!worker_version.ok()) {
    return common::Result<Hello>::Failure(worker_version.error());
  }
  parsed.worker_version = std::move(worker_version).TakeValue();
  auto capabilities = GetCapabilities(message);
  if (!capabilities.ok()) {
    return common::Result<Hello>::Failure(capabilities.error());
  }
  parsed.capabilities = std::move(capabilities).TakeValue();
  return common::Result<Hello>::Success(std::move(parsed));
}

common::Result<EventBatch> ParseEventBatch(
    const boost::json::object& message) {
  const boost::json::value* events_value = message.if_contains("events");
  if (events_value == nullptr || !events_value->is_array()) {
    return common::Result<EventBatch>::Failure(
        "events message requires an \"events\" array");
  }
  const boost::json::array& array = events_value->get_array();
  if (array.size() > kMaxEventsPerBatch) {
    return common::Result<EventBatch>::Failure(
        "events batch exceeds the maximum size");
  }
  EventBatch batch;
  batch.events.reserve(array.size());
  for (const boost::json::value& item : array) {
    if (!item.is_object()) {
      return common::Result<EventBatch>::Failure(
          "each event must be a JSON object");
    }
    const boost::json::object& event_object = item.get_object();
    IncomingEvent event;
    auto session_id = GetStringField(event_object, "session_id");
    if (!session_id.ok()) {
      return common::Result<EventBatch>::Failure(session_id.error());
    }
    if (session_id.value().empty()) {
      return common::Result<EventBatch>::Failure("session_id must not be empty");
    }
    event.session_id = std::move(session_id).TakeValue();
    auto seq = GetInt64Field(event_object, "seq");
    if (!seq.ok()) {
      return common::Result<EventBatch>::Failure(seq.error());
    }
    if (seq.value() < 1) {
      return common::Result<EventBatch>::Failure("seq must be >= 1");
    }
    event.seq = seq.value();
    auto event_type = GetStringField(event_object, "event_type");
    if (!event_type.ok()) {
      return common::Result<EventBatch>::Failure(event_type.error());
    }
    if (event_type.value().empty()) {
      return common::Result<EventBatch>::Failure(
          "event_type must not be empty");
    }
    event.event_type = std::move(event_type).TakeValue();
    const boost::json::value* payload = event_object.if_contains("payload");
    if (payload != nullptr) {
      event.payload = *payload;
    }
    batch.events.push_back(std::move(event));
  }
  return common::Result<EventBatch>::Success(std::move(batch));
}

std::string BuildWelcome(std::string_view machine_id,
                         std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kWelcome;
  object["protocol_version"] = kProtocolVersion;
  object["machine_id"] = machine_id;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildCursorAck(std::string_view session_id,
                           std::int64_t acked_seq,
                           std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kCursorAck;
  object["session_id"] = session_id;
  object["acked_seq"] = acked_seq;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildError(std::string_view code, std::string_view message,
                       std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kError;
  object["code"] = code;
  object["message"] = message;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildMachineNotification(std::string_view machine_id) {
  boost::json::object object;
  object["type"] = message_type::kMachine;
  object["machine_id"] = machine_id;
  return SerializeJson(object);
}

std::string BuildEventNotification(std::string_view machine_id, std::int64_t id,
                                   std::string_view session_id, std::int64_t seq,
                                   std::string_view event_type,
                                   const boost::json::value& payload,
                                   std::int64_t received_at_ms) {
  boost::json::object object;
  object["type"] = message_type::kEvent;
  object["machine_id"] = machine_id;
  object["id"] = id;
  object["session_id"] = session_id;
  object["seq"] = seq;
  object["event_type"] = event_type;
  object["payload"] = payload;
  object["received_at_ms"] = received_at_ms;
  return SerializeJson(object);
}

}  // namespace agent_hub::protocol
