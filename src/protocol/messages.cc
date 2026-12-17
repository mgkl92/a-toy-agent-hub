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

bool SetError(std::string* error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
  return false;
}

bool GetStringField(const boost::json::object& object, std::string_view key,
                    std::string* out, std::string* error) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return SetError(error, "missing string field: " + std::string(key));
  }
  if (!value->is_string()) {
    return SetError(error, "field is not a string: " + std::string(key));
  }
  std::string_view text = value->as_string();
  out->assign(text);
  return true;
}

bool GetOptionalStringField(const boost::json::object& object,
                            std::string_view key, std::string* out,
                            std::string* error) {
  if (object.if_contains(key) == nullptr) {
    out->clear();
    return true;
  }
  return GetStringField(object, key, out, error);
}

bool GetInt64Field(const boost::json::object& object, std::string_view key,
                   std::int64_t* out, std::string* error) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return SetError(error, "missing integer field: " + std::string(key));
  }
  if (value->is_int64()) {
    *out = value->get_int64();
    return true;
  }
  if (value->is_uint64() &&
      value->get_uint64() <=
          static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    *out = static_cast<std::int64_t>(value->get_uint64());
    return true;
  }
  return SetError(error, "field is not an integer: " + std::string(key));
}

bool GetCapabilities(const boost::json::object& object,
                     std::vector<std::string>* out, std::string* error) {
  out->clear();
  const boost::json::value* value = object.if_contains("capabilities");
  if (value == nullptr) {
    return true;
  }
  if (!value->is_array()) {
    return SetError(error, "field is not an array: capabilities");
  }
  for (const boost::json::value& item : value->get_array()) {
    if (!item.is_string()) {
      return SetError(error, "capabilities entries must be strings");
    }
    std::string_view text = item.as_string();
    out->emplace_back(text);
  }
  return true;
}

}  // namespace

bool ParseJson(std::string_view text, boost::json::value* out,
               std::string* error) {
  boost::system::error_code ec;
  boost::json::value parsed = boost::json::parse(text, ec);
  if (ec) {
    return SetError(error, "invalid JSON: " + ec.message());
  }
  *out = std::move(parsed);
  return true;
}

std::string SerializeJson(const boost::json::value& value) {
  return boost::json::serialize(value);
}

bool GetMessageType(const boost::json::value& message, std::string_view* type,
                    std::string* error) {
  if (!message.is_object()) {
    return SetError(error, "message must be a JSON object");
  }
  const boost::json::object& object = message.get_object();
  const boost::json::value* value = object.if_contains("type");
  if (value == nullptr || !value->is_string()) {
    return SetError(error, "message requires a string \"type\" field");
  }
  std::string_view text = value->as_string();
  if (text.empty()) {
    return SetError(error, "message \"type\" must not be empty");
  }
  *type = text;
  return true;
}

bool ParseHello(const boost::json::object& message, Hello* out,
                std::string* error) {
  Hello parsed;
  std::int64_t version = 0;
  if (!GetInt64Field(message, "protocol_version", &version, error)) {
    return false;
  }
  if (version < 0 || version > 1000000) {
    return SetError(error, "protocol_version out of range");
  }
  parsed.protocol_version = static_cast<int>(version);
  if (!GetStringField(message, "machine_id", &parsed.machine_id, error)) {
    return false;
  }
  if (parsed.machine_id.empty()) {
    return SetError(error, "machine_id must not be empty");
  }
  if (!GetOptionalStringField(message, "hostname", &parsed.hostname, error) ||
      !GetOptionalStringField(message, "os", &parsed.os, error) ||
      !GetOptionalStringField(message, "arch", &parsed.arch, error) ||
      !GetOptionalStringField(message, "worker_version", &parsed.worker_version,
                              error) ||
      !GetCapabilities(message, &parsed.capabilities, error)) {
    return false;
  }
  *out = std::move(parsed);
  return true;
}

bool ParseHeartbeat(const boost::json::object& /*message*/, std::string* error) {
  (void)error;
  return true;
}

bool ParseEventBatch(const boost::json::object& message, EventBatch* out,
                     std::string* error) {
  const boost::json::value* events_value = message.if_contains("events");
  if (events_value == nullptr || !events_value->is_array()) {
    return SetError(error, "events message requires an \"events\" array");
  }
  const boost::json::array& array = events_value->get_array();
  if (array.size() > kMaxEventsPerBatch) {
    return SetError(error, "events batch exceeds the maximum size");
  }
  EventBatch batch;
  batch.events.reserve(array.size());
  for (const boost::json::value& item : array) {
    if (!item.is_object()) {
      return SetError(error, "each event must be a JSON object");
    }
    const boost::json::object& event_object = item.get_object();
    IncomingEvent event;
    if (!GetStringField(event_object, "session_id", &event.session_id, error)) {
      return false;
    }
    if (event.session_id.empty()) {
      return SetError(error, "session_id must not be empty");
    }
    if (!GetInt64Field(event_object, "seq", &event.seq, error)) {
      return false;
    }
    if (event.seq < 1) {
      return SetError(error, "seq must be >= 1");
    }
    if (!GetStringField(event_object, "event_type", &event.event_type, error)) {
      return false;
    }
    if (event.event_type.empty()) {
      return SetError(error, "event_type must not be empty");
    }
    const boost::json::value* payload = event_object.if_contains("payload");
    if (payload != nullptr) {
      event.payload = *payload;
    }
    batch.events.push_back(std::move(event));
  }
  *out = std::move(batch);
  return true;
}

std::string BuildWelcome(std::string_view machine_id) {
  boost::json::object object;
  object["type"] = message_type::kWelcome;
  object["protocol_version"] = kProtocolVersion;
  object["machine_id"] = machine_id;
  return SerializeJson(object);
}

std::string BuildCursorAck(std::string_view session_id,
                           std::int64_t acked_seq) {
  boost::json::object object;
  object["type"] = message_type::kCursorAck;
  object["session_id"] = session_id;
  object["acked_seq"] = acked_seq;
  return SerializeJson(object);
}

std::string BuildError(std::string_view code, std::string_view message) {
  boost::json::object object;
  object["type"] = message_type::kError;
  object["code"] = code;
  object["message"] = message;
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
