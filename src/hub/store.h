#ifndef AGENT_HUB_SRC_HUB_STORE_H_
#define AGENT_HUB_SRC_HUB_STORE_H_

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/json/object.hpp>
#include <boost/json/value.hpp>
#include <boost/system/error_code.hpp>

#include "common/crypto.h"
#include "common/result.h"
#include "hub/config.h"
#include "hub/sqlite.h"
#include "protocol/capabilities.h"
#include "protocol/messages.h"

namespace agent_hub::hub {

inline constexpr std::string_view kGitHookSyntheticMachine = "hub-git";

struct CursorAck {
  std::string session_id;
  std::int64_t acked_seq = 0;
};

struct AcceptedEvent {
  std::int64_t id = 0;
  std::string session_id;
  std::int64_t seq = 0;
  std::string event_type;
  boost::json::value payload;
  std::int64_t received_at_ms = 0;
};

struct EventBatchResult {
  std::vector<CursorAck> acks;
  std::vector<AcceptedEvent> accepted;
  std::vector<std::int64_t> delivered_agent_messages;
};

struct GitAuditEventResult {
  bool inserted = false;
  AcceptedEvent event;
};

struct PullRequestRecord {
  std::int64_t number = 0;
  std::string url;
  std::string state;
  std::string title;
  std::string head_branch;
  std::string base_branch;
  std::int64_t created_at_ms = 0;
  std::int64_t updated_at_ms = 0;
  std::optional<std::int64_t> merged_at_ms;
};

boost::json::object PullRequestToJson(const PullRequestRecord& pull_request);

struct PullRequestStateUpdate {
  std::string url;
  std::string state;
  std::string title;
  std::string head_branch;
  std::string base_branch;
};

struct TaskRecord {
  std::int64_t id = 0;
  std::string title;
  std::string goal;
  std::string repo;
  std::string base_ref;
  std::string branch;
  std::vector<std::string> required_capabilities;
  std::vector<std::string> path_scope;
  std::string execution_mode = std::string(protocol::kExecutionModeLaunch);
  std::string state;
  std::string owner_machine;
  std::string owner_session;
  std::int64_t created_at_ms = 0;
  std::int64_t updated_at_ms = 0;
  std::optional<PullRequestRecord> pull_request;
};

boost::json::object TaskToJson(const TaskRecord& task);

struct LeaseRecord {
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

boost::json::object LeaseToJson(const LeaseRecord& lease);

struct GateRecord {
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

boost::json::object GateToJson(const GateRecord& gate);

struct NewTask {
  std::string title;
  std::string goal;
  std::string repo;
  std::string base_ref;
  std::vector<std::string> required_capabilities;
  std::vector<std::string> path_scope;
  std::string execution_mode = std::string(protocol::kExecutionModeLaunch);
  std::string attach_code_hash;
};

struct TaskUpdateResult {
  TaskRecord task;
  std::vector<LeaseRecord> released_leases;
};

struct TaskCancelResult {
  TaskRecord task;
  std::vector<LeaseRecord> released_leases;
  std::vector<GateRecord> denied_gates;
};

struct GatePendingResult {
  GateRecord gate;
  TaskRecord task;
};

struct GateDecisionResult {
  GateRecord gate;
  TaskRecord task;
  std::vector<LeaseRecord> released_leases;
};

struct CheckpointRecord {
  std::int64_t id = 0;
  std::int64_t task_id = 0;
  std::string source_machine;
  boost::json::value payload;
  std::string dropped_fields_note;
  std::int64_t created_at_ms = 0;
};

boost::json::object CheckpointToJson(const CheckpointRecord& checkpoint);

struct AlertRecord {
  std::int64_t id = 0;
  std::string type;
  std::string dedupe_key;
  std::string state;
  std::string machine_id;
  std::string session_id;
  std::int64_t task_id = 0;
  std::string branch;
  std::string message;
  boost::json::value details;
  std::int64_t trigger_count = 0;
  std::int64_t first_triggered_at_ms = 0;
  std::int64_t last_triggered_at_ms = 0;
  std::optional<std::int64_t> resolved_at_ms;
};

boost::json::object AlertToJson(const AlertRecord& alert);

struct AlertConfig {
  std::int64_t session_stuck_ms = kDefaultSessionStuckMs;
  std::int64_t heartbeat_lost_ms = kDefaultHeartbeatLostMs;
  std::int64_t token_budget_tokens = kDefaultTokenBudgetTokens;
};

struct NewCheckpoint {
  std::int64_t task_id = 0;
  std::string source_machine;
  boost::json::object payload;
  std::string dropped_fields_note;
};

struct CheckpointExportSource {
  std::int64_t task_id = 0;
  std::string machine_id;
  std::string session_id;
  std::vector<protocol::CheckpointEvent> events;
};

struct LeaseReleaseResult {
  std::vector<LeaseRecord> released_leases;
  std::vector<std::int64_t> failed_tasks;
};

struct ExpireResult {
  std::vector<LeaseRecord> leases;
  std::vector<GateRecord> gates;
};

struct MachineRecord {
  std::string machine_id;
  std::string display_name;
  std::string os;
  std::string arch;
  std::string worker_version;
  std::vector<std::string> capabilities;
  std::vector<protocol::RepositoryDescriptor> repositories;
  std::vector<protocol::RuntimeDescriptor> runtimes;
  bool revoked = false;
  std::int64_t first_seen_ms = 0;
  std::int64_t last_seen_ms = 0;
};

struct WorkspaceRecord {
  std::int64_t id = 0;
  std::string machine_id;
  std::string kind;
  std::string repo;
  std::string base_ref;
  std::string branch;
  std::string head_commit;
  std::string state;
  std::int64_t created_at_ms = 0;
  std::int64_t updated_at_ms = 0;
};

struct ManagedSessionRecord {
  std::string session_id;
  std::string machine_id;
  std::string connection_id;
  std::int64_t workspace_id = 0;
  std::string runtime;
  int runtime_protocol_version = 0;
  std::string adapter;
  std::optional<protocol::SessionCapabilities> capabilities;
  std::string resume_history_session_id;
  std::string agent_name;
  std::string agent_version;
  std::string state;
  std::string active_turn_id;
  std::int64_t created_at_ms = 0;
  std::int64_t updated_at_ms = 0;
  std::optional<std::int64_t> closed_at_ms;
  std::string error_code;
  std::string error_message;
  std::int64_t last_item_seq = 0;
  WorkspaceRecord workspace;
};

struct ManagedSessionTurnRecord {
  std::string session_id;
  std::string turn_id;
  std::int64_t seq = 0;
  std::string state;
  std::string stop_reason;
  std::string error_code;
  std::string error_message;
  std::int64_t started_at_ms = 0;
  std::optional<std::int64_t> completed_at_ms;
};

struct ManagedSessionDetail {
  ManagedSessionRecord session;
  std::vector<ManagedSessionTurnRecord> turns;
};

struct SessionItemRecord {
  std::string session_id;
  std::string item_id;
  std::int64_t item_seq = 0;
  std::string turn_id;
  std::string kind;
  boost::json::value payload;
  bool completed = false;
  bool truncated = false;
  std::int64_t outbox_seq = 0;
  std::int64_t created_at_ms = 0;
  std::int64_t updated_at_ms = 0;
};

struct SessionItemPage {
  std::vector<SessionItemRecord> items;
  std::int64_t next_cursor = 0;
  bool has_more = false;
};

struct CreateManagedSessionInput {
  std::string session_id;
  std::string machine_id;
  std::string connection_id;
  std::string workspace_kind = "git";
  std::string repo;
  std::string base_ref;
  std::string runtime;
  int runtime_protocol_version = 0;
  std::string adapter;
  std::optional<protocol::SessionCapabilities> capabilities;
  std::string resume_history_session_id;
};

struct CompleteManagedSessionInput {
  std::string session_id;
  std::string workspace_kind = "git";
  std::string branch;
  std::string head_commit;
  int runtime_protocol_version = 0;
  std::string agent_name;
  std::string agent_version;
};

boost::json::object WorkspaceToJson(const WorkspaceRecord& workspace);
boost::json::object ManagedSessionToJson(const ManagedSessionRecord& session);
boost::json::object ManagedSessionTurnToJson(
    const ManagedSessionTurnRecord& turn);
boost::json::object ManagedSessionDetailToJson(
    const ManagedSessionDetail& detail);
boost::json::object SessionItemRecordToJson(const SessionItemRecord& item);

struct TaskDetailRecord {
  TaskRecord task;
  bool has_session = false;
  ManagedSessionDetail session;
  std::vector<GateRecord> gates;
  std::vector<AlertRecord> alerts;
};

boost::json::object TaskDetailToJson(const TaskDetailRecord& detail);

// Filters for the read-only event mirror snapshot.
struct EventQuery {
  int limit = 200;
  std::string machine_id;
  std::string session_id;
  std::int64_t task_id = 0;
  std::string search;
};

// Owns the SQLite ledger. All database work is serialized on one worker
// thread behind a bounded queue; writes use the read-write connection and
// queries use the read-only connection guarded by a mutex. Completion
// callbacks are posted to the io_context, never run on the worker thread.
class Store {
 public:
  static constexpr std::size_t kMaxPendingDbOps = 1024;
  static constexpr std::int64_t kMaxLeaseTtlMs = kMaxLedgerTtlMs;

  Store(boost::asio::io_context* io, std::string db_path,
        std::int64_t gate_ttl_ms = kDefaultGateTtlMs,
        AlertConfig alert_config = {});
  ~Store();

  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;

  // Opens the database, applies migrations and starts the worker thread.
  // Must be called once before any other method.
  bool Open(std::string* error);

  // Drains already queued database work and stops the worker thread.
  void Close();

  using Completion = std::function<void(boost::system::error_code)>;
  using SnapshotCompletion =
      std::function<void(common::Result<boost::json::value>)>;
  using BoolCompletion = std::function<void(common::Result<bool>)>;
  template <typename T>
  using ResultCompletion = std::function<void(common::Result<T>)>;

  void UpsertMachine(const protocol::Hello& hello,
                     common::Sha256Digest token_hash, Completion complete);
  void TouchMachine(std::string machine_id, std::int64_t seen_ms,
                    Completion complete);
  void RecordEventBatch(
      std::string machine_id, std::vector<protocol::IncomingEvent> events,
      std::function<void(boost::system::error_code, EventBatchResult)>
          complete);

  // Records a hub git-hook audit event under the synthetic machine "hub-git"
  // and session "git:<repo>". The line number is the idempotency key so a
  // restarted hub can rescan the audit file without duplicating events.
  bool RecordGitAuditEventAsync(
      std::string repo, std::int64_t seq, std::string event_type,
      boost::json::value payload,
      std::function<void(boost::system::error_code, GitAuditEventResult)>
          complete);

  // Coordination mutations. All transitions run as single-writer SQLite
  // transactions and report stable error codes on business-rule failures.
  void CreateTaskAsync(NewTask task, ResultCompletion<TaskRecord> complete);
  void GetTaskAsync(std::int64_t task_id,
                    ResultCompletion<TaskRecord> complete);
  void GetTaskDetailAsync(std::int64_t task_id,
                          ResultCompletion<TaskDetailRecord> complete);
  // Links a pending managed task to its provisioned managed session and
  // marks it running.
  void LinkManagedTaskAsync(std::int64_t task_id, std::string session_id,
                            ResultCompletion<TaskRecord> complete);
  // Updates a non-terminal managed task state, used when turn startup fails.
  void UpdateManagedTaskStateAsync(std::int64_t task_id, std::string state,
                                   ResultCompletion<TaskRecord> complete);
  // Links a freshly created forge pull request to a task that already has a
  // branch. A task can only have one associated pull request.
  void CreatePullRequestAsync(std::int64_t task_id, std::int64_t number,
                              std::string url, std::string title,
                              std::string head_branch, std::string base_branch,
                              ResultCompletion<TaskRecord> complete);
  // Updates the stored pull request snapshot from forge state.
  void RefreshPullRequestAsync(std::int64_t task_id,
                               PullRequestStateUpdate update,
                               ResultCompletion<TaskRecord> complete);
  void ClaimTaskAsync(std::string machine_id,
                      protocol::TaskClaimRequest request,
                      ResultCompletion<TaskRecord> complete);
  // Associates an already-running local session with a pending attach-mode
  // task using its one-time attach code.
  void AttachTaskAsync(std::string machine_id,
                       protocol::AttachSessionRequest request,
                       ResultCompletion<TaskRecord> complete);
  // Replaces the attach code hash for a pending attach-mode task.
  void RotateAttachCodeAsync(std::int64_t task_id,
                             std::string attach_code_hash,
                             ResultCompletion<TaskRecord> complete);
  void UpdateTaskStateAsync(std::string machine_id,
                            protocol::TaskUpdateRequest request,
                            ResultCompletion<TaskUpdateResult> complete);
  void CancelTaskAsync(std::int64_t task_id,
                       ResultCompletion<TaskCancelResult> complete);
  void AcquireLeaseAsync(std::string machine_id,
                         protocol::LeaseAcquireRequest request,
                         ResultCompletion<LeaseRecord> complete);
  void RenewLeaseAsync(std::string machine_id,
                       protocol::LeaseRenewRequest request,
                       ResultCompletion<LeaseRecord> complete);
  void ReleaseLeaseAsync(std::string machine_id,
                         protocol::LeaseReleaseRequest request,
                         ResultCompletion<LeaseRecord> complete);
  void RevokeLeaseAsync(std::int64_t lease_id,
                        ResultCompletion<LeaseRecord> complete);
  void ReleaseLeasesForMachineAsync(
      std::string machine_id, ResultCompletion<LeaseReleaseResult> complete);
  void RequestGateAsync(std::string machine_id, protocol::GateRequest request,
                        ResultCompletion<GatePendingResult> complete);
  void RequestSessionPermissionAsync(std::string machine_id,
                                      protocol::PermissionRequest request,
                                      ResultCompletion<GatePendingResult> complete);
  void DecideGateAsync(std::int64_t gate_id, bool approve,
                       ResultCompletion<GateDecisionResult> complete);
  void ExpireLedgerAsync(std::int64_t now_ms,
                         ResultCompletion<ExpireResult> complete);
  // Deletes events whose hub-received time is older than retention_ms.
  // retention_ms <= 0 disables pruning. Returns the number removed.
  void PruneEventsAsync(std::int64_t now_ms, std::int64_t retention_ms,
                        ResultCompletion<int> complete);
  // Deletes consumed agent messages whose consumption time is older than
  // retention_ms. Queued and delivered messages are never pruned.
  // retention_ms <= 0 disables pruning. Returns the number removed.
  void PruneAgentMessagesAsync(std::int64_t now_ms,
                               std::int64_t retention_ms,
                               ResultCompletion<int> complete);
  // Deletes resolved alerts whose resolution time is older than retention_ms.
  // Active alerts are never pruned. retention_ms <= 0 disables pruning.
  // Returns the number removed.
  void PruneAlertsAsync(std::int64_t now_ms, std::int64_t retention_ms,
                        ResultCompletion<int> complete);
  // Deletes session items older than retention_ms only for terminal
  // managed sessions (closed, lost or failed). Live sessions are never
  // pruned. retention_ms <= 0 disables pruning. Returns the number removed.
  void PruneSessionItemsAsync(std::int64_t now_ms, std::int64_t retention_ms,
                              ResultCompletion<int> complete);

  // Loads a task's owning session events for a worker-side handoff export.
  void PrepareCheckpointExportAsync(
      std::int64_t task_id,
      ResultCompletion<CheckpointExportSource> complete);
  // Persists a validated neutral checkpoint for a task.
  void CreateCheckpointAsync(NewCheckpoint checkpoint,
                             ResultCompletion<CheckpointRecord> complete);
  // Loads a stored checkpoint for import on another machine.
  void GetCheckpointAsync(std::int64_t checkpoint_id,
                          ResultCompletion<CheckpointRecord> complete);

  // Persists an agent-to-agent message from machine_id's session to a
  // target machine session. The target machine must be registered; both
  // session rows are created on demand.
  void SendAgentMessageAsync(
      std::string machine_id, protocol::AgentMessageSendRequest request,
      ResultCompletion<protocol::AgentMessage> complete);
  // Persists an operator-originated message from the reserved hub/operator
  // identity to a target machine session. The target machine must be
  // registered; only the target session row is created on demand.
  void SendOperatorMessageAsync(
      std::string target_machine_id, std::string target_session_id,
      std::string body,
      ResultCompletion<protocol::AgentMessage> complete);
  // Returns queued messages addressed to a machine for push on reconnect.
  void PendingAgentMessagesForMachineAsync(
      std::string machine_id,
      ResultCompletion<std::vector<protocol::AgentMessage>> complete);
  // Returns up to 100 delivered but unconsumed messages for a local session.
  void ListAgentInboxAsync(
      std::string machine_id, std::string session_id,
      ResultCompletion<std::vector<protocol::AgentMessage>> complete);
  // Marks a delivered message consumed by the target session. Repeating the
  // call for an already consumed message is idempotent.
  void ConsumeAgentMessageAsync(
      std::string machine_id, std::string session_id,
      std::int64_t message_id,
      ResultCompletion<protocol::AgentMessage> complete);

  // Asynchronous read-only snapshots. Queries run on the database worker
  // thread and complete on the io_context.
  void SnapshotMachinesAsync(std::int64_t now_ms,
                             SnapshotCompletion complete);
  void SnapshotSessionsAsync(SnapshotCompletion complete);
  void SnapshotEventsAsync(EventQuery query, SnapshotCompletion complete);
  void SnapshotTasksAsync(SnapshotCompletion complete);
  void SnapshotLeasesAsync(SnapshotCompletion complete);
  void SnapshotGatesAsync(SnapshotCompletion complete);
  void SnapshotCheckpointsAsync(SnapshotCompletion complete);
  void SnapshotAlertsAsync(int limit, SnapshotCompletion complete);
  void SnapshotAgentMessagesAsync(SnapshotCompletion complete);
  void GetMachineAsync(std::string machine_id,
                       ResultCompletion<MachineRecord> complete);
  void SnapshotManagedSessionsAsync(SnapshotCompletion complete);
  void GetManagedSessionAsync(std::string session_id,
                              ResultCompletion<ManagedSessionDetail> complete);
  void CreateManagedSessionProvisioningAsync(
      CreateManagedSessionInput input,
      ResultCompletion<ManagedSessionRecord> complete);
  void CompleteManagedSessionProvisioningAsync(
      CompleteManagedSessionInput input,
      ResultCompletion<ManagedSessionRecord> complete);
  void FailManagedSessionProvisioningAsync(
      std::string session_id, std::string error_code,
      std::string error_message, ResultCompletion<ManagedSessionRecord> complete);
  void StartManagedTurnAsync(
      std::string session_id, ResultCompletion<ManagedSessionTurnRecord> complete);
  void AbortManagedTurnStartAsync(std::string session_id,
                                  std::string turn_id,
                                  std::string error_code,
                                  std::string error_message,
                                  ResultCompletion<ManagedSessionRecord> complete);
  void UpsertSessionItemAsync(
      std::string machine_id, protocol::SessionItemUpsert upsert,
      ResultCompletion<protocol::SessionItemAck> complete);
  void CompleteManagedTurnAsync(
      std::string machine_id, protocol::SessionTurnCompleted completed,
      ResultCompletion<ManagedSessionRecord> complete);
  void MarkManagedSessionLostAsync(
      std::string machine_id, protocol::SessionLost lost,
      ResultCompletion<ManagedSessionRecord> complete);
  void MarkConnectionManagedSessionsLostAsync(
      std::string machine_id, std::string connection_id,
      ResultCompletion<std::vector<std::string>> complete);
  void CloseManagedSessionAsync(
      std::string session_id,
      ResultCompletion<ManagedSessionRecord> complete);
  void ListSessionItemsAsync(
      std::string session_id, std::int64_t after_seq, int limit,
      ResultCompletion<SessionItemPage> complete);
  void CheckWorkspaceRemovableAsync(
      std::int64_t workspace_id,
      ResultCompletion<WorkspaceRecord> complete);
  void MarkWorkspaceRemovedAsync(
      std::int64_t workspace_id,
      ResultCompletion<WorkspaceRecord> complete);

  // Re-evaluates clock-driven alerts, resolves cleared alerts and returns
  // alerts created/updated/resolved since the previous sweep (for UI delta
  // notifications). Runs on the database worker thread.
  void EvaluateAlertsAsync(
      std::int64_t now_ms,
      ResultCompletion<std::vector<AlertRecord>> complete);

  // Returns whether the machine's configured token is revoked in the
  // ledger. A different token hash for the same machine is treated as a
  // rotated credential and is not revoked. Unknown machines are reported as
  // not revoked.
  void IsMachineRevokedAsync(std::string machine_id,
                             common::Sha256Digest token_hash,
                             BoolCompletion complete);
  // Marks a machine revoked. The value is true when a machine row existed.
  void RevokeMachineAsync(std::string machine_id, BoolCompletion complete);

 private:
  struct DbOp {
    std::function<boost::system::error_code(sqlite3*)> run;
    std::function<void(boost::system::error_code)> complete;
  };

  template <typename T>
  void SubmitDb(std::function<common::Result<T>(sqlite3*)> work,
                std::function<void(common::Result<T>)> complete);
  void SubmitSnapshot(
      std::function<common::Result<boost::json::value>(SqliteConnection*)>
          query,
      SnapshotCompletion complete);

  // Queues database work; reports backpressure through the completion
  // callback when the bounded queue is full or the store is shutting down.
  bool Enqueue(DbOp op);
  void DbWorkerLoop();
  bool Migrate(std::string* error);
  bool RecoverManagedSessionsOnStartup(std::string* error);

  boost::asio::io_context* io_;
  std::string db_path_;
  std::int64_t gate_ttl_ms_;
  AlertConfig alert_config_;
  SqliteConnection writer_db_;
  std::unique_ptr<SqliteConnection> read_db_;
  std::mutex read_mutex_;

  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<DbOp> queue_;
  bool stop_requested_ = false;
  bool opened_ = false;
  std::thread db_thread_;
};

}  // namespace agent_hub::hub

#endif  // AGENT_HUB_SRC_HUB_STORE_H_
