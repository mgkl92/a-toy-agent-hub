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
#include "protocol/capabilities.h"

namespace agent_hub::protocol {

inline constexpr int kProtocolVersion = 2;
inline constexpr int kAcpProtocolVersion = 1;
inline constexpr std::size_t kMaxEventsPerBatch = 256;
inline constexpr std::size_t kMaxAgentMessageBodyBytes = 64 * 1024;
inline constexpr std::size_t kMaxPromptBytes = 64 * 1024;
inline constexpr std::size_t kMaxSessionItemPayloadBytes = 256 * 1024;
inline constexpr std::size_t kMaxWorkspacePathBytes = 4096;
inline constexpr std::size_t kMaxWorkspaceFileBytes = 256 * 1024;
inline constexpr std::size_t kMaxWorkspaceGitOutputBytes = 256 * 1024;
inline constexpr std::size_t kMaxWorkspaceTreePathBytes = 256 * 1024;
inline constexpr int kMaxWorkspaceTreeDepth = 8;
inline constexpr int kMaxWorkspaceTreeEntries = 2000;
inline constexpr int kDefaultPiWebHistoryListLimit = 50;
inline constexpr int kMaxPiWebHistoryListLimit = 200;
inline constexpr int kDefaultPiWebHistoryMessageLimit = 30;
inline constexpr int kMaxPiWebHistoryMessageLimit = 100;
inline constexpr std::size_t kMaxPiWebHistoryTextBytes = 16 * 1024;
inline constexpr std::size_t kMaxPiWebHistoryThinkingBytes = 4 * 1024;
inline constexpr std::size_t kMaxPiWebHistoryPageBytes = 256 * 1024;
inline constexpr std::string_view kCorrelationIdField = "correlation_id";
inline constexpr std::string_view kExecutionModeLaunch = "launch";
inline constexpr std::string_view kExecutionModeAttach = "attach";
inline constexpr std::string_view kExecutionModeManaged = "managed";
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
inline constexpr std::string_view kManagedSessionCreated =
    "managed_session_created";
inline constexpr std::string_view kManagedSessionPromptAccepted =
    "managed_session_prompt_accepted";
inline constexpr std::string_view kManagedSessionCancelAccepted =
    "managed_session_cancel_accepted";
inline constexpr std::string_view kManagedSessionClosed =
    "managed_session_closed";
inline constexpr std::string_view kSessionItemUpsert = "session_item_upsert";
inline constexpr std::string_view kSessionDelta = "session_delta";
inline constexpr std::string_view kSessionTurnCompleted =
    "session_turn_completed";
inline constexpr std::string_view kSessionLost = "session_lost";
inline constexpr std::string_view kPermissionRequest = "permission_request";
inline constexpr std::string_view kWorkspaceList = "workspace_list";
inline constexpr std::string_view kWorkspaceRead = "workspace_read";
inline constexpr std::string_view kWorkspaceGitStatus = "workspace_git_status";
inline constexpr std::string_view kWorkspaceGitDiff = "workspace_git_diff";
inline constexpr std::string_view kWorkspaceRemove = "workspace_remove";
inline constexpr std::string_view kPiWebHistoryList = "pi_web_history_list";
inline constexpr std::string_view kPiWebHistoryRead = "pi_web_history_read";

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
inline constexpr std::string_view kManagedSessionCreate = "managed_session_create";
inline constexpr std::string_view kManagedSessionPrompt = "managed_session_prompt";
inline constexpr std::string_view kManagedSessionCancel = "managed_session_cancel";
inline constexpr std::string_view kManagedSessionClose = "managed_session_close";
inline constexpr std::string_view kSessionItemAck = "session_item_ack";
inline constexpr std::string_view kWorkspaceListed = "workspace_listed";
inline constexpr std::string_view kWorkspaceReadResult = "workspace_read_result";
inline constexpr std::string_view kWorkspaceGitStatusResult =
    "workspace_git_status_result";
inline constexpr std::string_view kWorkspaceGitDiffResult =
    "workspace_git_diff_result";
inline constexpr std::string_view kWorkspaceRemoved = "workspace_removed";
inline constexpr std::string_view kPiWebHistoryListed =
    "pi_web_history_listed";
inline constexpr std::string_view kPiWebHistoryReadResult =
    "pi_web_history_read_result";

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
inline constexpr std::string_view kManagedSessionNotification =
    "managed_session";
inline constexpr std::string_view kSessionItemNotification = "session_item";

}  // namespace message_type

struct RepositoryDescriptor {
  std::string name;
  std::string default_base_ref;
};

struct RuntimeDescriptor {
  std::string name;
  int protocol_version = 0;
  bool available = false;
  std::string agent_name;
  std::string agent_version;
  std::string adapter;
  std::optional<SessionCapabilities> capabilities;
};

struct Hello {
  int protocol_version = 0;
  std::string machine_id;
  std::string hostname;
  std::string os;
  std::string arch;
  std::string worker_version;
  std::vector<std::string> capabilities;
  std::vector<RepositoryDescriptor> repositories;
  std::vector<RuntimeDescriptor> runtimes;
  std::map<std::string, std::int64_t> resume_cursors;
  std::map<std::string, std::int64_t> item_cursors;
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

struct ManagedSessionCreateRequest {
  std::string session_id;
  std::int64_t workspace_id = 0;
  std::string workspace_kind = "git";
  std::string repo;
  std::string base_ref;
  std::string branch;
  std::string runtime;
  std::string resume_history_session_id;
};

struct ManagedSessionCreated {
  std::string session_id;
  std::int64_t workspace_id = 0;
  std::string workspace_kind = "git";
  std::string repo;
  std::string base_ref;
  std::string branch;
  std::string head_commit;
  std::string runtime;
  int runtime_protocol_version = 0;
  std::string agent_name;
  std::string agent_version;
};

struct ManagedSessionPromptRequest {
  std::string session_id;
  std::string turn_id;
  std::string prompt;
};

struct ManagedSessionCancelRequest {
  std::string session_id;
  std::string turn_id;
};

struct ManagedSessionCloseRequest {
  std::string session_id;
};

struct ManagedSessionActionAccepted {
  std::string session_id;
  std::string turn_id;
};

struct ManagedSessionClosed {
  std::string session_id;
};

struct SessionItem {
  std::string item_id;
  std::int64_t item_seq = 0;
  std::string turn_id;
  std::string kind;
  boost::json::object payload;
  bool completed = false;
  bool truncated = false;
};

struct SessionItemUpsert {
  std::string session_id;
  std::int64_t outbox_seq = 0;
  SessionItem item;
};

struct SessionItemAck {
  std::string session_id;
  std::int64_t acked_outbox_seq = 0;
};

struct SessionDelta {
  std::string session_id;
  std::string turn_id;
  std::string item_id;
  std::int64_t item_seq = 0;
  std::string kind;
  std::string delta;
};

struct SessionTurnCompleted {
  std::string session_id;
  std::string turn_id;
  std::string stop_reason;
  std::string error_code;
  std::string error_message;
};

struct SessionLost {
  std::string session_id;
  std::string reason;
  std::string message;
};

struct PermissionRequest {
  std::string session_id;
  std::string permission_id;
  boost::json::object tool_call;
  boost::json::array options;
  std::string risk_reason;
};

// Hub -> worker read-only workspace file and git requests. Workspaces are
// addressed by hub workspace metadata only; the worker resolves the local
// worktree path by workspace id and never accepts a host path from the hub.
struct WorkspaceListRequest {
  std::int64_t workspace_id = 0;
  std::string workspace_kind;
  std::string repo;
  std::string path;
  int depth = 1;
  int limit = 200;
};

struct WorkspaceReadRequest {
  std::int64_t workspace_id = 0;
  std::string workspace_kind;
  std::string repo;
  std::string path;
};

struct WorkspaceGitStatusRequest {
  std::int64_t workspace_id = 0;
  std::string workspace_kind;
  std::string repo;
  std::string path;
};

struct WorkspaceGitDiffRequest {
  std::int64_t workspace_id = 0;
  std::string workspace_kind;
  std::string repo;
  std::string path;
};

struct WorkspaceRemoveRequest {
  std::int64_t workspace_id = 0;
  std::string workspace_kind;
  std::string repo;
};

struct WorkspaceEntry {
  std::string path;
  std::string name;
  std::string type;
  std::int64_t size = 0;
  bool symlink = false;
};

struct WorkspaceListResult {
  bool ok = true;
  std::string code;
  std::string message;
  std::int64_t workspace_id = 0;
  std::string path;
  int depth = 1;
  int entry_limit = 200;
  bool truncated = false;
  std::vector<WorkspaceEntry> entries;
};

struct WorkspaceReadResult {
  bool ok = true;
  std::string code;
  std::string message;
  std::int64_t workspace_id = 0;
  std::string path;
  std::int64_t size = 0;
  std::string encoding;
  bool binary = false;
  bool too_large = false;
  bool truncated = false;
  std::int64_t max_bytes = 0;
  std::string content;
};

struct WorkspaceGitStatusEntry {
  std::string path;
  std::string state;
  std::string index_status;
  std::string worktree_status;
  std::string original_path;
  bool untracked = false;
};

struct WorkspaceGitStatusResult {
  bool ok = true;
  std::string code;
  std::string message;
  std::int64_t workspace_id = 0;
  std::string path;
  bool clean = true;
  bool truncated = false;
  std::vector<WorkspaceGitStatusEntry> entries;
};

struct WorkspaceGitDiffResult {
  bool ok = true;
  std::string code;
  std::string message;
  std::int64_t workspace_id = 0;
  std::string path;
  std::string diff;
  bool truncated = false;
  bool has_changes = false;
  std::vector<std::string> untracked;
  std::int64_t max_bytes = 0;
};

struct WorkspaceRemoveResult {
  bool ok = true;
  std::string code;
  std::string message;
  std::int64_t workspace_id = 0;
  std::string workspace_kind;
};

// Read-only Pi Web history requests. The hub addresses sessions by opaque
// session id; the worker resolves transcript files locally from its configured
// Pi Web agent directory and never accepts host paths from the hub. Message
// pages are read lazily from the end of the transcript using a byte cursor.
struct PiWebHistoryListRequest {
  int offset = 0;
  int limit = kDefaultPiWebHistoryListLimit;
};

struct PiWebHistorySession {
  std::string session_id;
  std::string title;
  std::string preview;
  std::string working_dir;
  std::int64_t message_count = 0;
  std::int64_t created_at_ms = 0;
  std::int64_t modified_at_ms = 0;
};

struct PiWebHistoryListResult {
  bool ok = true;
  std::string code;
  std::string message;
  int offset = 0;
  int limit = kDefaultPiWebHistoryListLimit;
  std::int64_t total = 0;
  bool has_more = false;
  std::vector<PiWebHistorySession> sessions;
};

struct PiWebHistoryReadRequest {
  std::string session_id;
  std::int64_t before_offset = 0;
  int limit = kDefaultPiWebHistoryMessageLimit;
};

struct PiWebHistoryMessage {
  std::string message_id;
  std::string role;
  std::string text;
  std::string thinking;
  std::string tool_name;
  std::string tool_call_id;
  bool is_error = false;
  bool truncated = false;
  std::int64_t timestamp_ms = 0;
};

struct PiWebHistoryReadResult {
  bool ok = true;
  std::string code;
  std::string message;
  std::string session_id;
  std::string title;
  std::string working_dir;
  std::int64_t message_count = 0;
  std::int64_t next_before_offset = 0;
  bool has_more = false;
  std::vector<PiWebHistoryMessage> messages;
};

boost::json::object SessionItemToJson(const SessionItem& item);
common::Result<SessionItem> ParseSessionItem(const boost::json::object& object);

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
common::Result<ManagedSessionCreateRequest> ParseManagedSessionCreate(
    const boost::json::object& message);
common::Result<ManagedSessionCreated> ParseManagedSessionCreated(
    const boost::json::object& message);
common::Result<ManagedSessionPromptRequest> ParseManagedSessionPrompt(
    const boost::json::object& message);
common::Result<ManagedSessionActionAccepted>
ParseManagedSessionPromptAccepted(const boost::json::object& message);
common::Result<ManagedSessionCancelRequest> ParseManagedSessionCancel(
    const boost::json::object& message);
common::Result<ManagedSessionActionAccepted>
ParseManagedSessionCancelAccepted(const boost::json::object& message);
common::Result<ManagedSessionCloseRequest> ParseManagedSessionClose(
    const boost::json::object& message);
common::Result<ManagedSessionClosed> ParseManagedSessionClosed(
    const boost::json::object& message);
common::Result<SessionItemUpsert> ParseSessionItemUpsert(
    const boost::json::object& message);
common::Result<SessionItemAck> ParseSessionItemAck(
    const boost::json::object& message);
common::Result<SessionDelta> ParseSessionDelta(
    const boost::json::object& message);
common::Result<SessionTurnCompleted> ParseSessionTurnCompleted(
    const boost::json::object& message);
common::Result<SessionLost> ParseSessionLost(
    const boost::json::object& message);
common::Result<PermissionRequest> ParsePermissionRequest(
    const boost::json::object& message);
common::Result<WorkspaceListRequest> ParseWorkspaceList(
    const boost::json::object& message);
common::Result<WorkspaceReadRequest> ParseWorkspaceRead(
    const boost::json::object& message);
common::Result<WorkspaceGitStatusRequest> ParseWorkspaceGitStatus(
    const boost::json::object& message);
common::Result<WorkspaceGitDiffRequest> ParseWorkspaceGitDiff(
    const boost::json::object& message);
common::Result<WorkspaceRemoveRequest> ParseWorkspaceRemove(
    const boost::json::object& message);
common::Result<WorkspaceListResult> ParseWorkspaceListed(
    const boost::json::object& message);
common::Result<WorkspaceReadResult> ParseWorkspaceReadResult(
    const boost::json::object& message);
common::Result<WorkspaceGitStatusResult> ParseWorkspaceGitStatusResult(
    const boost::json::object& message);
common::Result<WorkspaceGitDiffResult> ParseWorkspaceGitDiffResult(
    const boost::json::object& message);
common::Result<WorkspaceRemoveResult> ParseWorkspaceRemoved(
    const boost::json::object& message);
common::Result<PiWebHistoryListRequest> ParsePiWebHistoryList(
    const boost::json::object& message);
common::Result<PiWebHistoryListResult> ParsePiWebHistoryListed(
    const boost::json::object& message);
common::Result<PiWebHistoryReadRequest> ParsePiWebHistoryRead(
    const boost::json::object& message);
common::Result<PiWebHistoryReadResult> ParsePiWebHistoryReadResult(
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

// Builds serialized managed-session frames. Command responses echo the
// correlation id of the request they answer when one was supplied.
std::string BuildManagedSessionCreate(const ManagedSessionCreateRequest& request,
                                      std::string_view correlation_id = {});
std::string BuildManagedSessionCreated(const ManagedSessionCreated& result,
                                       std::string_view correlation_id = {});
std::string BuildManagedSessionPrompt(const ManagedSessionPromptRequest& request,
                                      std::string_view correlation_id = {});
std::string BuildManagedSessionPromptAccepted(
    const ManagedSessionActionAccepted& accepted,
    std::string_view correlation_id = {});
std::string BuildManagedSessionCancel(const ManagedSessionCancelRequest& request,
                                      std::string_view correlation_id = {});
std::string BuildManagedSessionCancelAccepted(
    const ManagedSessionActionAccepted& accepted,
    std::string_view correlation_id = {});
std::string BuildManagedSessionClose(const ManagedSessionCloseRequest& request,
                                     std::string_view correlation_id = {});
std::string BuildManagedSessionClosed(const ManagedSessionClosed& closed,
                                      std::string_view correlation_id = {});
std::string BuildSessionItemUpsert(const SessionItemUpsert& upsert);
std::string BuildSessionItemAck(const SessionItemAck& ack,
                                std::string_view correlation_id = {});
std::string BuildSessionDelta(const SessionDelta& delta);
std::string BuildSessionTurnCompleted(const SessionTurnCompleted& completed);
std::string BuildSessionLost(const SessionLost& lost);
std::string BuildPermissionRequestFrame(
    const PermissionRequest& request, std::string_view correlation_id = {});
std::string BuildWorkspaceList(const WorkspaceListRequest& request,
                               std::string_view correlation_id = {});
std::string BuildWorkspaceListed(const WorkspaceListResult& result,
                                 std::string_view correlation_id = {});
std::string BuildWorkspaceRead(const WorkspaceReadRequest& request,
                               std::string_view correlation_id = {});
std::string BuildWorkspaceReadResult(const WorkspaceReadResult& result,
                                     std::string_view correlation_id = {});
std::string BuildWorkspaceGitStatus(const WorkspaceGitStatusRequest& request,
                                    std::string_view correlation_id = {});
std::string BuildWorkspaceGitStatusResult(
    const WorkspaceGitStatusResult& result,
    std::string_view correlation_id = {});
std::string BuildWorkspaceGitDiff(const WorkspaceGitDiffRequest& request,
                                  std::string_view correlation_id = {});
std::string BuildWorkspaceGitDiffResult(
    const WorkspaceGitDiffResult& result,
    std::string_view correlation_id = {});
std::string BuildWorkspaceRemove(const WorkspaceRemoveRequest& request,
                                 std::string_view correlation_id = {});
std::string BuildWorkspaceRemoved(const WorkspaceRemoveResult& result,
                                  std::string_view correlation_id = {});
std::string BuildPiWebHistoryList(const PiWebHistoryListRequest& request,
                                  std::string_view correlation_id = {});
std::string BuildPiWebHistoryListed(const PiWebHistoryListResult& result,
                                    std::string_view correlation_id = {});
std::string BuildPiWebHistoryRead(const PiWebHistoryReadRequest& request,
                                  std::string_view correlation_id = {});
std::string BuildPiWebHistoryReadResult(
    const PiWebHistoryReadResult& result,
    std::string_view correlation_id = {});

// Builds serialized hub -> WebUI notifications.
std::string BuildManagedSessionNotification(std::string_view session_id);
std::string BuildSessionItemNotification(std::string_view session_id,
                                         const SessionItem& item);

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
