#ifndef AGENT_HUB_SRC_PROTOCOL_MESSAGES_H_
#define AGENT_HUB_SRC_PROTOCOL_MESSAGES_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json/value.hpp>

#include "common/result.h"

namespace agent_hub::protocol {

inline constexpr int kProtocolVersion = 1;
inline constexpr std::size_t kMaxEventsPerBatch = 256;
inline constexpr std::string_view kCorrelationIdField = "correlation_id";

// Message type discriminators shared by hub, workers, the WebUI and tests.
namespace message_type {

// Worker -> hub.
inline constexpr std::string_view kHello = "hello";
inline constexpr std::string_view kHeartbeat = "heartbeat";
inline constexpr std::string_view kEvents = "events";

// Hub -> worker.
inline constexpr std::string_view kWelcome = "welcome";
inline constexpr std::string_view kCursorAck = "cursor_ack";
inline constexpr std::string_view kError = "error";

// Hub -> WebUI notifications.
inline constexpr std::string_view kMachine = "machine";
inline constexpr std::string_view kEvent = "event";

}  // namespace message_type

struct Hello {
  int protocol_version = 0;
  std::string machine_id;
  std::string hostname;
  std::string os;
  std::string arch;
  std::string worker_version;
  std::vector<std::string> capabilities;
  std::map<std::string, std::int64_t> resume_cursors;
};

struct IncomingEvent {
  std::string session_id;
  std::int64_t seq = 0;
  std::string event_type;
  boost::json::value payload;
};

struct EventBatch {
  std::vector<IncomingEvent> events;
};

struct Welcome {
  int protocol_version = 0;
  std::string machine_id;
};

struct CursorAck {
  std::string session_id;
  std::int64_t acked_seq = 0;
};

struct ErrorFrame {
  std::string code;
  std::string message;
};

// JSON text helpers. Parsing never throws; failures are returned as values.
common::Result<boost::json::value> ParseJson(std::string_view text);
std::string SerializeJson(const boost::json::value& value);

// Reads required typed fields from a JSON object; failures return a Result.
common::Result<std::string> GetStringField(const boost::json::object& object,
                                           std::string_view key);
common::Result<std::int64_t> GetInt64Field(
    const boost::json::object& object, std::string_view key);

// Reads the required string "type" field of a JSON object message.
common::Result<std::string_view> GetMessageType(
    const boost::json::value& message);

// Reads the optional caller-chosen correlation id. Returns an empty string
// when the field is absent.
common::Result<std::string> GetCorrelationId(
    const boost::json::object& message);

// Parses a worker message whose type discriminator has already been checked.
common::Result<Hello> ParseHello(const boost::json::object& message);
common::Result<EventBatch> ParseEventBatch(const boost::json::object& message);

// Parses hub -> worker frames whose type discriminator has already been
// checked.
common::Result<Welcome> ParseWelcome(const boost::json::object& message);
common::Result<CursorAck> ParseCursorAck(const boost::json::object& message);
common::Result<ErrorFrame> ParseError(const boost::json::object& message);

// Builds serialized worker -> hub frames.
std::string BuildHello(const Hello& hello);
std::string BuildHeartbeat();
std::string BuildEvents(const std::vector<IncomingEvent>& events,
                        std::string_view correlation_id = {});

// Builds serialized hub -> worker frames. Responses echo the correlation id
// of the request they answer when one was supplied.
std::string BuildWelcome(std::string_view machine_id,
                         std::string_view correlation_id = {});
std::string BuildCursorAck(std::string_view session_id,
                           std::int64_t acked_seq,
                           std::string_view correlation_id = {});
std::string BuildError(std::string_view code, std::string_view message,
                       std::string_view correlation_id = {});

// Builds serialized hub -> WebUI notification frames.
std::string BuildMachineNotification(std::string_view machine_id);
std::string BuildEventNotification(std::string_view machine_id, std::int64_t id,
                                   std::string_view session_id, std::int64_t seq,
                                   std::string_view event_type,
                                   const boost::json::value& payload,
                                   std::int64_t received_at_ms);

}  // namespace agent_hub::protocol

#endif  // AGENT_HUB_SRC_PROTOCOL_MESSAGES_H_
