#ifndef AGENT_HUB_SRC_PROTOCOL_MESSAGES_H_
#define AGENT_HUB_SRC_PROTOCOL_MESSAGES_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json/value.hpp>

namespace agent_hub::protocol {

inline constexpr int kProtocolVersion = 1;
inline constexpr std::size_t kMaxEventsPerBatch = 256;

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

// JSON text helpers. Parsing never throws; it reports errors through `error`.
bool ParseJson(std::string_view text, boost::json::value* out,
               std::string* error);
std::string SerializeJson(const boost::json::value& value);

// Reads the required string "type" field of a JSON object message.
bool GetMessageType(const boost::json::value& message, std::string_view* type,
                    std::string* error);

// Parses a worker message whose type discriminator has already been checked.
bool ParseHello(const boost::json::object& message, Hello* out,
                std::string* error);
bool ParseHeartbeat(const boost::json::object& message, std::string* error);
bool ParseEventBatch(const boost::json::object& message, EventBatch* out,
                     std::string* error);

// Builds serialized hub -> worker frames.
std::string BuildWelcome(std::string_view machine_id);
std::string BuildCursorAck(std::string_view session_id, std::int64_t acked_seq);
std::string BuildError(std::string_view code, std::string_view message);

// Builds serialized hub -> WebUI notification frames.
std::string BuildMachineNotification(std::string_view machine_id);
std::string BuildEventNotification(std::string_view machine_id, std::int64_t id,
                                   std::string_view session_id, std::int64_t seq,
                                   std::string_view event_type,
                                   const boost::json::value& payload,
                                   std::int64_t received_at_ms);

}  // namespace agent_hub::protocol

#endif  // AGENT_HUB_SRC_PROTOCOL_MESSAGES_H_
