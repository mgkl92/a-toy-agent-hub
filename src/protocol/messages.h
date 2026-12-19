#ifndef AGENT_HUB_SRC_PROTOCOL_MESSAGES_H_
#define AGENT_HUB_SRC_PROTOCOL_MESSAGES_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json/value.hpp>

#include "common/result.h"

namespace agent_hub::protocol {

inline constexpr int kProtocolVersion = 1;
inline constexpr std::size_t kMaxEventsPerBatch = 256;
inline constexpr std::size_t kMaxAgentMessageBodyBytes = 64 * 1024;
inline constexpr std::string_view kCorrelationIdField = "correlation_id";
inline constexpr std::string_view kExecutionModeLaunch = "launch";
inline constexpr std::string_view kExecutionModeAttach = "attach";
// Reserved sender identity for operator-originated agent messages.
inline constexpr std::string_view kHubOperatorMachineId = "hub";
inline constexpr std::string_view kHubOperatorSessionId = "operator";

// Message type discriminators shared by hub, workers, the WebUI and tests.
namespace message_type {

// Worker -> hub.
inline constexpr std::string_view kHello = "hello";
inline constexpr std::string_view kHeartbeat = "heartbeat";
inline constexpr std::string_view kEvents = "events";
inline constexpr std::string_view kTaskClaim = "task_claim";
inline constexpr std::string_view kTaskUpdate = "task_update";
inline constexpr std::string_view kLeaseAcquire = "lease_acquire";
inline constexpr std::string_view kLeaseRenew = "lease_renew";
inline constexpr std::string_view kLeaseRelease = "lease_release";
inline constexpr std::string_view kGateRequest = "gate_request";
inline constexpr std::string_view kAttachSession = "attach_session";
inline constexpr std::string_view kCheckpointExported = "checkpoint_exported";
inline constexpr std::string_view kCheckpointImported = "checkpoint_imported";
inline constexpr std::string_view kAgentMessageSend = "agent_message_send";
inline constexpr std::string_view kAgentInboxFetch = "agent_inbox_fetch";
inline constexpr std::string_view kAgentMessageConsume = "agent_message_consume";

// Hub -> worker.
inline constexpr std::string_view kWelcome = "welcome";
inline constexpr std::string_view kCursorAck = "cursor_ack";
inline constexpr std::string_view kError = "error";
inline constexpr std::string_view kTaskClaimed = "task_claimed";
inline constexpr std::string_view kTaskUpdated = "task_updated";
inline constexpr std::string_view kLeaseGranted = "lease_granted";
inline constexpr std::string_view kLeaseRenewed = "lease_renewed";
inline constexpr std::string_view kLeaseReleased = "lease_released";
inline constexpr std::string_view kLeaseRevoked = "lease_revoked";
inline constexpr std::string_view kGatePending = "gate_pending";
inline constexpr std::string_view kGateDecision = "gate_decision";
inline constexpr std::string_view kSessionAttached = "session_attached";
inline constexpr std::string_view kCheckpointExportRequest =
    "checkpoint_export_request";
inline constexpr std::string_view kCheckpointImportRequest =
    "checkpoint_import_request";
inline constexpr std::string_view kAgentMessageSent = "agent_message_sent";
inline constexpr std::string_view kAgentMessageConsumed =
    "agent_message_consumed";
inline constexpr std::string_view kAgentMessage = "agent_message";
inline constexpr std::string_view kAgentInbox = "agent_inbox";

// Hub -> WebUI notifications.
inline constexpr std::string_view kMachine = "machine";
inline constexpr std::string_view kEvent = "event";
inline constexpr std::string_view kTask = "task";
inline constexpr std::string_view kLease = "lease";
inline constexpr std::string_view kGate = "gate";
inline constexpr std::string_view kCheckpoint = "checkpoint";
inline constexpr std::string_view kAlert = "alert";
inline constexpr std::string_view kAgentMessageNotification =
    "agent_message";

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

struct TaskClaimRequest {
  std::int64_t task_id = 0;
  std::string session_id;
};

struct TaskUpdateRequest {
  std::int64_t task_id = 0;
  std::string state;
  std::string session_id;
};

struct LeaseAcquireRequest {
  std::string repo;
  std::string path_glob;
  std::int64_t task_id = 0;
  std::int64_t ttl_ms = 0;
  std::string session_id;
};

struct LeaseRenewRequest {
  std::int64_t lease_id = 0;
  std::int64_t ttl_ms = 0;
};

struct LeaseReleaseRequest {
  std::int64_t lease_id = 0;
};

struct GateRequest {
  std::int64_t task_id = 0;
  std::string session_id;
  boost::json::value operation;
  std::string risk_reason;
};

struct AttachSessionRequest {
  std::string attach_code;
  std::string session_id;
  std::string runtime;
  std::string label;
};

struct CheckpointEvent {
  std::int64_t seq = 0;
  std::string event_type;
  boost::json::value payload;
};

struct CheckpointExportRequest {
  std::int64_t task_id = 0;
  std::string session_id;
  std::string system_prompt;
  std::vector<CheckpointEvent> events;
};

struct CheckpointImportRequest {
  std::int64_t checkpoint_id = 0;
  std::int64_t task_id = 0;
  std::string source_machine;
  boost::json::value checkpoint;
};

struct AgentMessageSendRequest {
  std::string session_id;
  std::string target_machine_id;
  std::string target_session_id;
  std::string body;
};

struct AgentMessage {
  std::int64_t id = 0;
  std::string from_machine_id;
  std::string from_session_id;
  std::string to_machine_id;
  std::string to_session_id;
  std::string body;
  std::string state;
  std::int64_t created_at_ms = 0;
  std::optional<std::int64_t> delivered_at_ms;
  std::optional<std::int64_t> consumed_at_ms;
};

struct AgentInboxFetchRequest {
  std::string session_id;
};

struct AgentMessageConsumeRequest {
  std::string session_id;
  std::int64_t message_id = 0;
};

struct AgentInbox {
  std::string session_id;
  std::vector<AgentMessage> messages;
};

struct CheckpointExportResult {
  bool ok = false;
  boost::json::object checkpoint;
  std::string dropped_fields_note;
  std::string code;
  std::string message;
};

struct CheckpointImportResult {
  bool ok = false;
  std::string session_id;
  std::string dropped_fields_note;
  std::string code;
  std::string message;
};

struct TaskInfo {
  std::int64_t id = 0;
  std::string title;
  std::string goal;
  std::string repo;
  std::string base_ref;
  std::string branch;
  std::vector<std::string> required_capabilities;
  std::vector<std::string> path_scope;
  std::string execution_mode = std::string(kExecutionModeLaunch);
  std::string state;
  std::string owner_machine;
  std::string owner_session;
  std::int64_t created_at_ms = 0;
  std::int64_t updated_at_ms = 0;
};

struct AttachSessionResult {
  TaskInfo task;
  std::string session_id;
};

struct LeaseInfo {
  std::int64_t id = 0;
  std::string repo;
  std::string path_glob;
  std::string holder_machine;
  std::string holder_session;
  std::int64_t task_id = 0;
  std::int64_t granted_at_ms = 0;
  std::int64_t expires_at_ms = 0;
  std::string state;
};

struct GateInfo {
  std::int64_t id = 0;
  std::int64_t task_id = 0;
  std::string machine_id;
  std::string session_id;
  boost::json::value operation;
  std::string risk_reason;
  std::string state;
  std::string decided_by;
  std::optional<std::int64_t> decided_at_ms;
  std::int64_t created_at_ms = 0;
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
common::Result<TaskClaimRequest> ParseTaskClaim(
    const boost::json::object& message);
common::Result<TaskUpdateRequest> ParseTaskUpdate(
    const boost::json::object& message);
common::Result<LeaseAcquireRequest> ParseLeaseAcquire(
    const boost::json::object& message);
common::Result<LeaseRenewRequest> ParseLeaseRenew(
    const boost::json::object& message);
common::Result<LeaseReleaseRequest> ParseLeaseRelease(
    const boost::json::object& message);
common::Result<GateRequest> ParseGateRequest(
    const boost::json::object& message);
common::Result<AttachSessionRequest> ParseAttachSession(
    const boost::json::object& message);
common::Result<CheckpointExportRequest> ParseCheckpointExportRequest(
    const boost::json::object& message);
common::Result<CheckpointImportRequest> ParseCheckpointImportRequest(
    const boost::json::object& message);
common::Result<AgentMessageSendRequest> ParseAgentMessageSend(
    const boost::json::object& message);
common::Result<AgentInboxFetchRequest> ParseAgentInboxFetch(
    const boost::json::object& message);
common::Result<AgentMessageConsumeRequest> ParseAgentMessageConsume(
    const boost::json::object& message);
common::Result<TaskInfo> ParseTaskInfo(const boost::json::object& object);
common::Result<LeaseInfo> ParseLeaseInfo(const boost::json::object& object);
common::Result<GateInfo> ParseGateInfo(const boost::json::object& object);

// Parses hub -> worker frames whose type discriminator has already been
// checked.
common::Result<Welcome> ParseWelcome(const boost::json::object& message);
common::Result<CursorAck> ParseCursorAck(const boost::json::object& message);
common::Result<ErrorFrame> ParseError(const boost::json::object& message);
common::Result<TaskInfo> ParseTaskClaimed(const boost::json::object& message);
common::Result<TaskInfo> ParseTaskUpdated(const boost::json::object& message);
common::Result<LeaseInfo> ParseLeaseGranted(
    const boost::json::object& message);
common::Result<LeaseInfo> ParseLeaseRenewed(
    const boost::json::object& message);
common::Result<LeaseInfo> ParseLeaseReleased(
    const boost::json::object& message);
common::Result<LeaseInfo> ParseLeaseRevoked(
    const boost::json::object& message);
common::Result<GateInfo> ParseGatePending(const boost::json::object& message);
common::Result<GateInfo> ParseGateDecision(
    const boost::json::object& message);
common::Result<AttachSessionResult> ParseSessionAttached(
    const boost::json::object& message);
common::Result<CheckpointExportResult> ParseCheckpointExported(
    const boost::json::object& message);
common::Result<CheckpointImportResult> ParseCheckpointImported(
    const boost::json::object& message);
common::Result<AgentMessage> ParseAgentMessageFrame(
    const boost::json::object& message);
common::Result<AgentInbox> ParseAgentInbox(
    const boost::json::object& message);

boost::json::object AgentMessageToJson(const AgentMessage& message);

// Builds serialized worker -> hub frames.
std::string BuildHello(const Hello& hello);
std::string BuildHeartbeat();
std::string BuildEvents(const std::vector<IncomingEvent>& events,
                        std::string_view correlation_id = {});
std::string BuildTaskClaim(const TaskClaimRequest& request,
                           std::string_view correlation_id = {});
std::string BuildTaskUpdate(const TaskUpdateRequest& request,
                            std::string_view correlation_id = {});
std::string BuildLeaseAcquire(const LeaseAcquireRequest& request,
                              std::string_view correlation_id = {});
std::string BuildLeaseRenew(const LeaseRenewRequest& request,
                            std::string_view correlation_id = {});
std::string BuildLeaseRelease(const LeaseReleaseRequest& request,
                              std::string_view correlation_id = {});
std::string BuildGateRequestFrame(const GateRequest& request,
                                  std::string_view correlation_id = {});
std::string BuildAttachSession(const AttachSessionRequest& request,
                               std::string_view correlation_id = {});
std::string BuildCheckpointExported(const boost::json::object& checkpoint,
                                    std::string_view dropped_fields_note,
                                    std::string_view correlation_id = {});
std::string BuildCheckpointExportedError(
    std::string_view code, std::string_view message,
    std::string_view correlation_id = {});
std::string BuildCheckpointImported(std::string_view session_id,
                                    std::string_view dropped_fields_note,
                                    std::string_view correlation_id = {});
std::string BuildCheckpointImportedError(
    std::string_view code, std::string_view message,
    std::string_view correlation_id = {});
std::string BuildAgentMessageSend(const AgentMessageSendRequest& request,
                                  std::string_view correlation_id = {});
std::string BuildAgentInboxFetch(const AgentInboxFetchRequest& request,
                                 std::string_view correlation_id = {});
std::string BuildAgentMessageConsume(
    const AgentMessageConsumeRequest& request,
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
std::string BuildTaskClaimed(const boost::json::object& task,
                             std::string_view correlation_id = {});
std::string BuildTaskUpdated(const boost::json::object& task,
                             std::string_view correlation_id = {});
std::string BuildLeaseGranted(const boost::json::object& lease,
                              std::string_view correlation_id = {});
std::string BuildLeaseRenewed(const boost::json::object& lease,
                              std::string_view correlation_id = {});
std::string BuildLeaseReleased(const boost::json::object& lease,
                               std::string_view correlation_id = {});
std::string BuildLeaseRevoked(const boost::json::object& lease);
std::string BuildGatePending(const boost::json::object& gate,
                             std::string_view correlation_id = {});
std::string BuildGateDecision(const boost::json::object& gate);
std::string BuildSessionAttached(const boost::json::object& task,
                                 std::string_view session_id,
                                 std::string_view correlation_id = {});
std::string BuildCheckpointExportRequest(
    const CheckpointExportRequest& request,
    std::string_view correlation_id = {});
std::string BuildCheckpointImportRequest(
    const CheckpointImportRequest& request,
    std::string_view correlation_id = {});
std::string BuildAgentMessageSent(const boost::json::object& message,
                                  std::string_view correlation_id = {});
std::string BuildAgentMessageConsumed(const boost::json::object& message,
                                      std::string_view correlation_id = {});
std::string BuildAgentMessage(const boost::json::object& message);
std::string BuildAgentInbox(const AgentInbox& inbox,
                            std::string_view correlation_id = {});

// Builds serialized hub -> WebUI notification frames.
std::string BuildMachineNotification(std::string_view machine_id);
std::string BuildEventNotification(std::string_view machine_id, std::int64_t id,
                                   std::string_view session_id, std::int64_t seq,
                                   std::string_view event_type,
                                   const boost::json::value& payload,
                                   std::int64_t received_at_ms);
std::string BuildTaskNotification(std::int64_t task_id);
std::string BuildLeaseNotification(std::int64_t lease_id);
std::string BuildGateNotification(std::int64_t gate_id);
std::string BuildCheckpointNotification(std::int64_t checkpoint_id);
std::string BuildAlertNotification(std::int64_t alert_id);
std::string BuildAgentMessageNotification(std::int64_t message_id);

}  // namespace agent_hub::protocol

#endif  // AGENT_HUB_SRC_PROTOCOL_MESSAGES_H_
