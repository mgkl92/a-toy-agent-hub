#ifndef AGENT_HUB_SRC_WORKER_TASK_RUNNER_H_
#define AGENT_HUB_SRC_WORKER_TASK_RUNNER_H_

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/json/object.hpp>

#include "common/result.h"
#include "protocol/messages.h"
#include "worker/config.h"
#include "worker/process_executor.h"
#include "worker/spool.h"

namespace agent_hub::worker {

// Executes at most one claimed task per connection: claims the next eligible
// pending task, advances it to running, acquires and renews path-leases,
// prepares a git worktree, enforces gate rules, runs the configured runtime
// argv and reports lifecycle/output events through the spool.
class TaskRunner : public std::enable_shared_from_this<TaskRunner> {
 public:
  using Executor = boost::asio::any_io_executor;
  using RequestCompletion =
      std::function<void(common::Result<boost::json::object>)>;

  struct Callbacks {
    std::function<void(std::string frame, std::string correlation_id,
                       RequestCompletion complete)>
        send_request;
    std::function<void()> wake;
  };

  TaskRunner(Executor executor, const WorkerConfig* config, Spool* spool,
             Callbacks callbacks);
  ~TaskRunner();

  TaskRunner(const TaskRunner&) = delete;
  TaskRunner& operator=(const TaskRunner&) = delete;

  void Start();
  void Stop();
  void OnLeaseRevoked(const protocol::LeaseInfo& lease);
  void OnGateDecision(const protocol::GateInfo& gate);
  bool ReserveAttach(const std::string& session_id);
  void ReleaseAttachReservation(const std::string& session_id);
  bool StartAttachedTask(protocol::TaskInfo task,
                         const std::string& session_id);
  void OnSessionEvent(const std::string& session_id,
                      std::string_view event_type);

 private:
  struct RequestWaiter {
    bool done = false;
    common::Result<boost::json::object> result;
    boost::asio::steady_timer timer;

    explicit RequestWaiter(Executor executor)
        : timer(std::move(executor)) {}
  };

  struct GateWait {
    std::int64_t gate_id = 0;
    bool ready = false;
    protocol::GateInfo decision;
    boost::asio::steady_timer timer;

    explicit GateWait(Executor executor) : timer(std::move(executor)) {}
  };

  struct ActiveTask {
    std::int64_t task_id = 0;
    std::string session_id;
    std::string repo;
    std::string branch;
    std::string worktree_path;
    std::string last_reported_commit;
    std::vector<std::int64_t> lease_ids;
    std::shared_ptr<OperationControl> operation_control;
    std::shared_ptr<OperationControl> branch_operation;
    std::shared_ptr<GateWait> gate_wait;
    boost::asio::steady_timer renew_timer;
    boost::asio::steady_timer branch_timer;
    boost::asio::steady_timer attach_timer;
    bool worktree_prepared = false;
    bool runtime_started = false;
    bool attached = false;
    bool attach_finished = false;
    bool done = false;
    bool abort_requested = false;
    std::string abort_reason;

    explicit ActiveTask(Executor executor)
        : renew_timer(std::move(executor)),
          branch_timer(std::move(executor)),
          attach_timer(std::move(executor)) {}
  };

  struct ExecutionOutcome {
    enum class Kind { kProceed, kCompleted, kFailed, kHubTerminal, kStopped };
    Kind kind = Kind::kFailed;
    std::string reason;
  };

  boost::asio::awaitable<void> RunLoop();
  boost::asio::awaitable<ExecutionOutcome> BeginTaskExecution(
      std::shared_ptr<ActiveTask> active, const protocol::TaskInfo& task);
  boost::asio::awaitable<ExecutionOutcome> RunTaskStages(
      std::shared_ptr<ActiveTask> active, const protocol::TaskInfo& task);
  boost::asio::awaitable<ExecutionOutcome> RunAttachedStages(
      std::shared_ptr<ActiveTask> active, const protocol::TaskInfo& task);
  ExecutionOutcome ClassifyAttachedState(const ActiveTask& active,
                                         bool after_wait);
  boost::asio::awaitable<void> FinishTask(
      std::shared_ptr<ActiveTask> active, const protocol::TaskInfo& task,
      ExecutionOutcome outcome);
  boost::asio::awaitable<void> ExecuteTask(protocol::TaskInfo task,
                                           std::string session_id);
  boost::asio::awaitable<void> ExecuteAttachedTask(
      std::shared_ptr<ActiveTask> active, protocol::TaskInfo task);
  boost::asio::awaitable<void> LeaseRenewLoop(
      std::shared_ptr<ActiveTask> active);
  boost::asio::awaitable<void> BranchProgressLoop(
      std::shared_ptr<ActiveTask> active);
  boost::asio::awaitable<void> ReportBranchProgress(
      std::shared_ptr<ActiveTask> active, bool final_report);
  boost::asio::awaitable<void> ReleaseLeases(
      std::shared_ptr<ActiveTask> active);
  boost::asio::awaitable<common::Result<protocol::TaskInfo>> SendTaskUpdate(
      std::int64_t task_id, std::string_view state,
      std::string_view session_id);
  boost::asio::awaitable<common::Result<protocol::GateInfo>>
  WaitForGateDecision(std::shared_ptr<ActiveTask> active,
                      std::int64_t gate_id);
  boost::asio::awaitable<common::Result<boost::json::object>> Request(
      std::string_view prefix,
      std::function<std::string(std::string_view)> build);
  boost::asio::awaitable<void> WaitMs(int milliseconds);

  std::string NextCorrelationId(std::string_view prefix);
  void EmitEvent(const std::string& session_id, std::string_view event_type,
                 boost::json::object payload);
  void AbortActive(const std::string& reason);
  Operation BuildRuntimeOperation(const protocol::TaskInfo& task,
                                  const std::string& worktree_path,
                                  const std::string& session_id) const;

  Executor executor_;
  const WorkerConfig* config_;
  Spool* spool_;
  Callbacks callbacks_;
  ProcessExecutor process_executor_;
  boost::asio::steady_timer sleep_timer_;
  std::shared_ptr<ActiveTask> active_task_;
  std::map<std::int64_t, protocol::GateInfo> pending_gate_decisions_;
  std::string attach_reservation_session_;
  bool attach_ended_before_start_ = false;
  std::uint64_t correlation_counter_ = 0;
  bool started_ = false;
  bool stopped_ = false;
};

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_TASK_RUNNER_H_
