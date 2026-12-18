#include "worker/task_runner.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/json.hpp>
#include <glog/logging.h>

#include "common/crypto.h"
#include "common/result.h"
#include "protocol/messages.h"
#include "worker/gate_policy.h"
#include "worker/git_worktree.h"
#include "worker/process_executor.h"

namespace agent_hub::worker {
namespace {

namespace asio = boost::asio;
namespace json = boost::json;
using Clock = std::chrono::steady_clock;

std::string ExpandTemplate(std::string_view tmpl,
                           const std::map<std::string, std::string>& vars) {
  std::string out;
  out.reserve(tmpl.size());
  std::size_t i = 0;
  while (i < tmpl.size()) {
    if (tmpl[i] == '{') {
      const std::size_t close = tmpl.find('}', i + 1);
      if (close != std::string_view::npos) {
        const std::string name(tmpl.substr(i + 1, close - i - 1));
        const auto found = vars.find(name);
        if (found != vars.end()) {
          out.append(found->second);
          i = close + 1;
          continue;
        }
      }
    }
    out.push_back(tmpl[i]);
    ++i;
  }
  return out;
}

json::object OperationToJson(const Operation& operation) {
  json::object object;
  json::array argv;
  for (const std::string& arg : operation.argv) {
    argv.push_back(json::value(arg));
  }
  object["argv"] = std::move(argv);
  object["working_directory"] = operation.working_directory;
  object["timeout_ms"] = operation.timeout_ms;
  json::object environment;
  for (const auto& [key, value] : operation.env_overrides) {
    environment[key] = value;
  }
  object["environment"] = std::move(environment);
  return object;
}

std::string MakeSessionId(const std::string& machine_id) {
  return "worker-" + machine_id + "-" + common::RandomHex(8);
}

bool IsHubTerminalCode(std::string_view code) {
  return code == "invalid_state" || code == "task_not_owned" ||
         code == "task_not_found";
}

}  // namespace

TaskRunner::TaskRunner(Executor executor, const WorkerConfig* config,
                       Spool* spool, Callbacks callbacks)
    : executor_(std::move(executor)),
      config_(config),
      spool_(spool),
      callbacks_(std::move(callbacks)),
      process_executor_(executor_),
      sleep_timer_(executor_) {}

TaskRunner::~TaskRunner() = default;

void TaskRunner::Start() {
  if (started_ || stopped_ || config_ == nullptr) {
    return;
  }
  started_ = true;
  auto self = shared_from_this();
  asio::co_spawn(
      executor_,
      [self]() -> asio::awaitable<void> { co_await self->RunLoop(); },
      asio::detached);
}

void TaskRunner::Stop() {
  if (stopped_) {
    return;
  }
  stopped_ = true;
  sleep_timer_.cancel();
  AbortActive("connection_closed");
  if (active_task_ != nullptr) {
    active_task_->renew_timer.cancel();
    active_task_->branch_timer.cancel();
    active_task_->attach_timer.cancel();
    if (active_task_->branch_operation != nullptr) {
      active_task_->branch_operation->Cancel();
    }
    if (active_task_->operation_control != nullptr) {
      active_task_->operation_control->Cancel();
    }
  }
}

void TaskRunner::AbortActive(const std::string& reason) {
  if (active_task_ == nullptr || active_task_->done) {
    return;
  }
  if (active_task_->abort_reason.empty()) {
    active_task_->abort_reason = reason;
  }
  active_task_->abort_requested = true;
  if (active_task_->operation_control != nullptr) {
    active_task_->operation_control->Cancel();
  }
  if (active_task_->branch_operation != nullptr) {
    active_task_->branch_operation->Cancel();
  }
  active_task_->branch_timer.cancel();
  active_task_->attach_timer.cancel();
  if (active_task_->gate_wait != nullptr) {
    active_task_->gate_wait->timer.cancel();
  }
}

void TaskRunner::OnLeaseRevoked(const protocol::LeaseInfo& lease) {
  if (active_task_ == nullptr || active_task_->done) {
    return;
  }
  const auto found = std::find(active_task_->lease_ids.begin(),
                               active_task_->lease_ids.end(), lease.id);
  if (found != active_task_->lease_ids.end()) {
    AbortActive("lease_revoked:" + lease.state);
  }
}

void TaskRunner::OnGateDecision(const protocol::GateInfo& gate) {
  if (active_task_ == nullptr || active_task_->done) {
    return;
  }
  if (active_task_->gate_wait != nullptr &&
      active_task_->gate_wait->gate_id == gate.id &&
      !active_task_->gate_wait->ready) {
    active_task_->gate_wait->ready = true;
    active_task_->gate_wait->decision = gate;
    active_task_->gate_wait->timer.cancel();
    return;
  }
  if (pending_gate_decisions_.size() < 64) {
    pending_gate_decisions_[gate.id] = gate;
  }
}

bool TaskRunner::ReserveAttach(const std::string& session_id) {
  if (stopped_ || active_task_ != nullptr ||
      !attach_reservation_session_.empty()) {
    return false;
  }
  attach_reservation_session_ = session_id;
  attach_ended_before_start_ = false;
  return true;
}

void TaskRunner::ReleaseAttachReservation(const std::string& session_id) {
  if (attach_reservation_session_ == session_id) {
    attach_reservation_session_.clear();
    attach_ended_before_start_ = false;
  }
}

bool TaskRunner::StartAttachedTask(protocol::TaskInfo task,
                                   const std::string& session_id) {
  if (stopped_ || active_task_ != nullptr ||
      attach_reservation_session_ != session_id) {
    return false;
  }
  const bool ended_before_start = attach_ended_before_start_;
  attach_reservation_session_.clear();
  attach_ended_before_start_ = false;
  auto active = std::make_shared<ActiveTask>(executor_);
  active->task_id = task.id;
  active->session_id = session_id;
  active->repo = task.repo;
  active->branch = task.branch;
  active->attached = true;
  active->attach_finished = ended_before_start;
  active_task_ = active;
  pending_gate_decisions_.clear();
  auto self = shared_from_this();
  asio::co_spawn(
      executor_,
      [self, active, task = std::move(task)]() -> asio::awaitable<void> {
        co_await self->ExecuteAttachedTask(active, task);
      },
      asio::detached);
  return true;
}

void TaskRunner::OnSessionEvent(const std::string& session_id,
                                std::string_view event_type) {
  if (event_type != "session_shutdown") {
    return;
  }
  if (!attach_reservation_session_.empty() &&
      attach_reservation_session_ == session_id) {
    attach_ended_before_start_ = true;
    return;
  }
  if (active_task_ != nullptr && !active_task_->done &&
      active_task_->attached && active_task_->session_id == session_id) {
    active_task_->attach_finished = true;
    active_task_->attach_timer.cancel();
  }
}

std::string TaskRunner::NextCorrelationId(std::string_view prefix) {
  ++correlation_counter_;
  return std::string(prefix) + "-" + std::to_string(correlation_counter_) +
         "-" + common::RandomHex(4);
}

void TaskRunner::EmitEvent(const std::string& session_id,
                           std::string_view event_type,
                           boost::json::object payload) {
  auto appended = spool_->Append(session_id, std::string(event_type),
                                 boost::json::value(std::move(payload)));
  if (!appended.ok()) {
    LOG(WARNING) << "failed to spool worker event " << event_type << ": "
                 << appended.error();
    return;
  }
  if (callbacks_.wake) {
    callbacks_.wake();
  }
}

asio::awaitable<common::Result<boost::json::object>> TaskRunner::Request(
    std::string_view prefix,
    std::function<std::string(std::string_view)> build) {
  auto waiter = std::make_shared<RequestWaiter>(executor_);
  const std::string correlation_id = NextCorrelationId(prefix);
  const std::string frame = build(correlation_id);
  if (callbacks_.send_request) {
    callbacks_.send_request(
        frame, correlation_id,
        [waiter](common::Result<boost::json::object> result) {
          if (waiter->done) {
            return;
          }
          waiter->done = true;
          waiter->result = std::move(result);
          waiter->timer.cancel();
        });
  } else {
    waiter->done = true;
    waiter->result = common::Result<boost::json::object>::Failure(
        "connection_closed", "worker has no connection");
  }
  if (!waiter->done) {
    waiter->timer.expires_after(std::chrono::milliseconds(
        config_ != nullptr ? config_->task_request_timeout_ms : 10000));
    co_await waiter->timer.async_wait(asio::as_tuple(asio::use_awaitable));
    if (!waiter->done) {
      waiter->done = true;
      co_return common::Result<boost::json::object>::Failure(
          "request_timeout", "hub request timed out");
    }
  }
  co_return std::move(waiter->result);
}

asio::awaitable<void> TaskRunner::WaitMs(int milliseconds) {
  if (stopped_ || milliseconds <= 0) {
    co_return;
  }
  sleep_timer_.expires_after(std::chrono::milliseconds(milliseconds));
  co_await sleep_timer_.async_wait(asio::as_tuple(asio::use_awaitable));
}

boost::asio::awaitable<common::Result<protocol::TaskInfo>>
TaskRunner::SendTaskUpdate(std::int64_t task_id, std::string_view state,
                           std::string_view session_id) {
  protocol::TaskUpdateRequest update;
  update.task_id = task_id;
  update.state = std::string(state);
  update.session_id = std::string(session_id);
  auto response = co_await Request(
      "update", [update](std::string_view correlation_id) {
        return protocol::BuildTaskUpdate(update, correlation_id);
      });
  if (!response.ok()) {
    co_return common::Result<protocol::TaskInfo>::Failure(
        response.error_code(), response.error());
  }
  auto parsed = protocol::ParseTaskUpdated(response.value());
  if (!parsed.ok()) {
    co_return common::Result<protocol::TaskInfo>::Failure(
        "invalid_response", parsed.error());
  }
  co_return parsed;
}

boost::asio::awaitable<common::Result<protocol::GateInfo>>
TaskRunner::WaitForGateDecision(std::shared_ptr<ActiveTask> active,
                                std::int64_t gate_id) {
  auto wait = std::make_shared<GateWait>(executor_);
  wait->gate_id = gate_id;
  auto pending = pending_gate_decisions_.find(gate_id);
  if (pending != pending_gate_decisions_.end()) {
    wait->ready = true;
    wait->decision = std::move(pending->second);
    pending_gate_decisions_.erase(pending);
  }
  if (!wait->ready) {
    if (stopped_ || active->abort_requested) {
      co_return common::Result<protocol::GateInfo>::Failure(
          stopped_ ? "connection_closed" : "cancelled",
          active->abort_reason.empty() ? "gate wait aborted"
                                       : active->abort_reason);
    }
    active->gate_wait = wait;
    wait->timer.expires_at(Clock::time_point::max());
    co_await wait->timer.async_wait(asio::as_tuple(asio::use_awaitable));
    if (active->gate_wait == wait) {
      active->gate_wait.reset();
    }
  }
  if (wait->ready) {
    co_return common::Result<protocol::GateInfo>::Success(
        std::move(wait->decision));
  }
  co_return common::Result<protocol::GateInfo>::Failure(
      stopped_ ? "connection_closed" : "cancelled",
      active->abort_reason.empty() ? "gate wait aborted"
                                   : active->abort_reason);
}

Operation TaskRunner::BuildRuntimeOperation(
    const protocol::TaskInfo& task, const std::string& worktree_path,
    const std::string& session_id) const {
  std::map<std::string, std::string> vars;
  vars["task_id"] = std::to_string(task.id);
  vars["repo"] = task.repo;
  vars["branch"] = task.branch;
  vars["base_ref"] = task.base_ref;
  vars["title"] = task.title;
  vars["goal"] = task.goal;
  vars["worktree"] = worktree_path;
  vars["session_id"] = session_id;
  vars["machine_id"] = config_->machine_id;

  Operation operation;
  operation.argv.push_back(ExpandTemplate(config_->runtime_command, vars));
  for (const std::string& arg : config_->runtime_args) {
    operation.argv.push_back(ExpandTemplate(arg, vars));
  }
  operation.working_directory = worktree_path;
  operation.timeout_ms = config_->task_timeout_ms;
  operation.max_output_bytes = 16 * 1024;
  operation.env_overrides["AGENT_HUB_TASK_ID"] = std::to_string(task.id);
  operation.env_overrides["AGENT_HUB_MACHINE_ID"] = config_->machine_id;
  operation.env_overrides["AGENT_HUB_SESSION_ID"] = session_id;
  operation.env_overrides["AGENT_HUB_REPO"] = task.repo;
  operation.env_overrides["AGENT_HUB_BRANCH"] = task.branch;
  operation.env_overrides["AGENT_HUB_WORKTREE"] = worktree_path;
  operation.env_overrides["AGENT_HUB_BASE_REF"] = task.base_ref;
  operation.env_overrides["AGENT_HUB_TASK_TITLE"] = task.title;
  operation.env_overrides["AGENT_HUB_TASK_GOAL"] = task.goal;
  return operation;
}

boost::asio::awaitable<TaskRunner::ExecutionOutcome>
TaskRunner::BeginTaskExecution(std::shared_ptr<ActiveTask> active,
                               const protocol::TaskInfo& task) {
  const std::string& session_id = active->session_id;

  json::object claimed;
  claimed["task_id"] = task.id;
  claimed["title"] = task.title;
  claimed["repo"] = task.repo;
  claimed["branch"] = task.branch;
  claimed["base_ref"] = task.base_ref;
  EmitEvent(session_id, "task_claimed", std::move(claimed));

  auto running = co_await SendTaskUpdate(task.id, "running", session_id);
  if (stopped_) {
    co_return ExecutionOutcome{ExecutionOutcome::Kind::kStopped,
                               "connection_closed"};
  }
  if (!running.ok()) {
    json::object failed;
    failed["task_id"] = task.id;
    failed["target"] = "running";
    failed["code"] = running.error_code();
    failed["message"] = running.error();
    EmitEvent(session_id, "task_update_failed", std::move(failed));
    const std::string& code = running.error_code();
    if (IsHubTerminalCode(code)) {
      co_return ExecutionOutcome{ExecutionOutcome::Kind::kHubTerminal, code};
    }
    co_return ExecutionOutcome{ExecutionOutcome::Kind::kFailed,
                               "task_update_failed:" + code};
  }
  json::object running_event;
  running_event["task_id"] = task.id;
  EmitEvent(session_id, "task_running", std::move(running_event));

  for (const std::string& scope : task.path_scope) {
    protocol::LeaseAcquireRequest lease_request;
    lease_request.repo = task.repo;
    lease_request.path_glob = scope;
    lease_request.task_id = task.id;
    lease_request.ttl_ms = config_->lease_ttl_ms;
    lease_request.session_id = session_id;
    auto response = co_await Request(
        "lease", [lease_request](std::string_view correlation_id) {
          return protocol::BuildLeaseAcquire(lease_request, correlation_id);
        });
    if (stopped_) {
      co_return ExecutionOutcome{ExecutionOutcome::Kind::kStopped,
                                 "connection_closed"};
    }
    if (!response.ok()) {
      json::object refused;
      refused["task_id"] = task.id;
      refused["repo"] = task.repo;
      refused["path_glob"] = scope;
      refused["code"] = response.error_code();
      refused["message"] = response.error();
      EmitEvent(session_id, "lease_refused", std::move(refused));
      co_return ExecutionOutcome{
          ExecutionOutcome::Kind::kFailed,
          "lease_acquire_failed:" + response.error_code()};
    }
    auto granted = protocol::ParseLeaseGranted(response.value());
    if (!granted.ok()) {
      co_return ExecutionOutcome{
          ExecutionOutcome::Kind::kFailed,
          "lease_granted_invalid_response"};
    }
    active->lease_ids.push_back(granted.value().id);
    json::object acquired;
    acquired["task_id"] = task.id;
    acquired["lease_id"] = granted.value().id;
    acquired["repo"] = granted.value().repo;
    acquired["path_glob"] = granted.value().path_glob;
    acquired["expires_at_ms"] = granted.value().expires_at_ms;
    EmitEvent(session_id, "lease_acquired", std::move(acquired));
  }
  if (!active->lease_ids.empty()) {
    auto self = shared_from_this();
    asio::co_spawn(
        executor_,
        [self, active]() -> asio::awaitable<void> {
          co_await self->LeaseRenewLoop(active);
        },
        asio::detached);
  }
  co_return ExecutionOutcome{ExecutionOutcome::Kind::kProceed, ""};
}

boost::asio::awaitable<TaskRunner::ExecutionOutcome>
TaskRunner::RunTaskStages(std::shared_ptr<ActiveTask> active,
                          const protocol::TaskInfo& task) {
  auto begun = co_await BeginTaskExecution(active, task);
  if (begun.kind != ExecutionOutcome::Kind::kProceed) {
    co_return begun;
  }
  const std::string& session_id = active->session_id;

  const auto repo_found = config_->repos.find(task.repo);
  if (repo_found == config_->repos.end()) {
    json::object failed;
    failed["task_id"] = task.id;
    failed["repo"] = task.repo;
    failed["error"] = "repository not configured on worker";
    EmitEvent(session_id, "worktree_failed", std::move(failed));
    co_return ExecutionOutcome{ExecutionOutcome::Kind::kFailed,
                               "repo_not_configured"};
  }
  WorktreeRequest worktree_request;
  worktree_request.git_command = config_->git_command;
  worktree_request.repo_name = task.repo;
  worktree_request.repo_path = repo_found->second;
  worktree_request.worktree_root = config_->worktree_root;
  worktree_request.machine_id = config_->machine_id;
  worktree_request.task_id = task.id;
  worktree_request.branch = task.branch;
  worktree_request.base_ref = task.base_ref;
  auto worktree =
      co_await PrepareTaskWorktree(&process_executor_, worktree_request);
  if (stopped_) {
    co_return ExecutionOutcome{ExecutionOutcome::Kind::kStopped,
                               "connection_closed"};
  }
  if (!worktree.ok) {
    json::object failed;
    failed["task_id"] = task.id;
    failed["repo"] = task.repo;
    failed["branch"] = task.branch;
    failed["error"] = worktree.error;
    EmitEvent(session_id, "worktree_failed", std::move(failed));
    co_return ExecutionOutcome{ExecutionOutcome::Kind::kFailed,
                               "worktree_failed"};
  }
  active->repo = task.repo;
  active->branch = task.branch;
  active->worktree_path = worktree.path;
  active->last_reported_commit = worktree.head_commit;
  active->worktree_prepared = true;
  json::object ready;
  ready["task_id"] = task.id;
  ready["path"] = worktree.path;
  ready["branch"] = task.branch;
  ready["head_commit"] = worktree.head_commit;
  EmitEvent(session_id, "worktree_ready", std::move(ready));
  {
    auto self = shared_from_this();
    asio::co_spawn(
        executor_,
        [self, active]() -> asio::awaitable<void> {
          co_await self->BranchProgressLoop(active);
        },
        asio::detached);
  }
  if (active->abort_requested) {
    co_return ExecutionOutcome{
        ExecutionOutcome::Kind::kFailed,
        active->abort_reason.empty() ? "aborted" : active->abort_reason};
  }

  Operation operation = BuildRuntimeOperation(task, worktree.path, session_id);
  json::object operation_json = OperationToJson(operation);
  const ShellInvocation shell = InspectShellInvocation(operation.argv);
  if (!shell.capability.empty()) {
    const bool allowed =
        std::find(task.required_capabilities.begin(),
                  task.required_capabilities.end(),
                  shell.capability) != task.required_capabilities.end();
    if (!allowed || !shell.has_explicit_command) {
      const std::string code =
          !allowed ? "shell_capability_missing"
                   : "shell_requires_explicit_command";
      json::object refused;
      refused["task_id"] = task.id;
      refused["code"] = code;
      refused["shell"] = shell.capability;
      const json::value* argv = operation_json.if_contains("argv");
      if (argv != nullptr) {
        refused["argv"] = *argv;
      }
      EmitEvent(session_id, "operation_refused", std::move(refused));
      co_return ExecutionOutcome{ExecutionOutcome::Kind::kFailed, code};
    }
  }
  GatePolicyConfig policy_config;
  policy_config.protected_branches = config_->protected_branches;
  policy_config.network_allowlist = config_->network_allowlist;
  const GateDecision gate = EvaluateOperation(operation.argv, policy_config);
  if (gate.requires_gate) {
    json::object requested;
    requested["task_id"] = task.id;
    requested["operation"] = operation_json;
    requested["risk_reason"] = gate.risk_reason;
    EmitEvent(session_id, "gate_requested", std::move(requested));

    protocol::GateRequest gate_request;
    gate_request.task_id = task.id;
    gate_request.session_id = session_id;
    gate_request.operation = json::value(operation_json);
    gate_request.risk_reason = gate.risk_reason;
    auto response = co_await Request(
        "gate", [gate_request](std::string_view correlation_id) {
          return protocol::BuildGateRequestFrame(gate_request,
                                                 correlation_id);
        });
    if (stopped_) {
      co_return ExecutionOutcome{ExecutionOutcome::Kind::kStopped,
                                 "connection_closed"};
    }
    if (!response.ok()) {
      json::object failed;
      failed["task_id"] = task.id;
      failed["code"] = response.error_code();
      failed["message"] = response.error();
      EmitEvent(session_id, "gate_request_failed", std::move(failed));
      const std::string& code = response.error_code();
      if (IsHubTerminalCode(code)) {
        co_return ExecutionOutcome{ExecutionOutcome::Kind::kHubTerminal,
                                   code};
      }
      co_return ExecutionOutcome{ExecutionOutcome::Kind::kFailed,
                                 "gate_request_failed:" + code};
    }
    auto pending = protocol::ParseGatePending(response.value());
    if (!pending.ok()) {
      co_return ExecutionOutcome{ExecutionOutcome::Kind::kFailed,
                                 "gate_pending_invalid_response"};
    }
    json::object pending_event;
    pending_event["task_id"] = task.id;
    pending_event["gate_id"] = pending.value().id;
    pending_event["risk_reason"] = pending.value().risk_reason;
    EmitEvent(session_id, "gate_pending", std::move(pending_event));

    auto decision_result =
        co_await WaitForGateDecision(active, pending.value().id);
    if (stopped_) {
      co_return ExecutionOutcome{ExecutionOutcome::Kind::kStopped,
                                 "connection_closed"};
    }
    if (!decision_result.ok()) {
      json::object failed;
      failed["task_id"] = task.id;
      failed["gate_id"] = pending.value().id;
      failed["code"] = decision_result.error_code();
      failed["message"] = decision_result.error();
      EmitEvent(session_id, "gate_wait_failed", std::move(failed));
      if (active->abort_requested) {
        co_return ExecutionOutcome{
            ExecutionOutcome::Kind::kFailed,
            active->abort_reason.empty() ? "gate_wait_aborted"
                                         : active->abort_reason};
      }
      co_return ExecutionOutcome{ExecutionOutcome::Kind::kFailed,
                                 "gate_wait_failed:" +
                                     decision_result.error_code()};
    }
    const protocol::GateInfo decided = decision_result.value();
    json::object decided_event;
    decided_event["task_id"] = task.id;
    decided_event["gate_id"] = decided.id;
    decided_event["state"] = decided.state;
    decided_event["decided_by"] = decided.decided_by;
    EmitEvent(session_id, "gate_decided", std::move(decided_event));
    if (decided.state != "approved") {
      json::object denied;
      denied["task_id"] = task.id;
      denied["gate_id"] = decided.id;
      denied["state"] = decided.state;
      denied["decided_by"] = decided.decided_by;
      EmitEvent(session_id, "gate_denied", std::move(denied));
      co_return ExecutionOutcome{ExecutionOutcome::Kind::kHubTerminal,
                                 "gate_" + decided.state};
    }
    if (active->abort_requested) {
      co_return ExecutionOutcome{
          ExecutionOutcome::Kind::kFailed,
          active->abort_reason.empty() ? "operation_cancelled"
                                       : active->abort_reason};
    }
  }

  auto control = std::make_shared<OperationControl>();
  active->operation_control = control;
  if (active->abort_requested || stopped_) {
    control->Cancel();
  }
  json::object started;
  started["task_id"] = task.id;
  json::array started_argv;
  for (const std::string& arg : operation.argv) {
    started_argv.push_back(json::value(arg));
  }
  started["argv"] = std::move(started_argv);
  started["working_directory"] = operation.working_directory;
  started["timeout_ms"] = config_->task_timeout_ms;
  active->runtime_started = true;
  EmitEvent(session_id, "runtime_started", std::move(started));
  OperationResult result =
      co_await process_executor_.Run(std::move(operation), control);
  if (active->operation_control == control) {
    active->operation_control.reset();
  }
  if (stopped_) {
    co_return ExecutionOutcome{ExecutionOutcome::Kind::kStopped,
                               "connection_closed"};
  }
  if (!result.stdout_text.empty() || result.stdout_truncated) {
    json::object output;
    output["task_id"] = task.id;
    output["stream"] = "stdout";
    output["text"] = result.stdout_text;
    output["truncated"] = result.stdout_truncated;
    EmitEvent(session_id, "runtime_output", std::move(output));
  }
  if (!result.stderr_text.empty() || result.stderr_truncated) {
    json::object output;
    output["task_id"] = task.id;
    output["stream"] = "stderr";
    output["text"] = result.stderr_text;
    output["truncated"] = result.stderr_truncated;
    EmitEvent(session_id, "runtime_output", std::move(output));
  }
  if (result.cancelled || active->abort_requested) {
    const std::string reason =
        active->abort_reason.empty() ? "operation_cancelled"
                                     : active->abort_reason;
    json::object cancelled;
    cancelled["task_id"] = task.id;
    cancelled["reason"] = reason;
    cancelled["exit_code"] = result.exit_code;
    EmitEvent(session_id, "operation_cancelled", std::move(cancelled));
    co_return ExecutionOutcome{ExecutionOutcome::Kind::kFailed, reason};
  }
  if (result.timed_out) {
    json::object timed_out;
    timed_out["task_id"] = task.id;
    timed_out["timeout_ms"] = config_->task_timeout_ms;
    EmitEvent(session_id, "operation_timeout", std::move(timed_out));
    co_return ExecutionOutcome{ExecutionOutcome::Kind::kFailed,
                               "operation_timeout"};
  }
  if (!result.launched || !result.error_code.empty()) {
    json::object failed;
    failed["task_id"] = task.id;
    failed["code"] = result.error_code;
    failed["message"] = result.error;
    EmitEvent(session_id, "operation_error", std::move(failed));
    co_return ExecutionOutcome{
        ExecutionOutcome::Kind::kFailed,
        result.error_code.empty() ? "operation_launch_failed"
                                  : result.error_code};
  }
  if (result.exit_code != 0) {
    co_return ExecutionOutcome{
        ExecutionOutcome::Kind::kFailed,
        "exit_code_" + std::to_string(result.exit_code)};
  }
  json::object finished;
  finished["task_id"] = task.id;
  finished["exit_code"] = result.exit_code;
  EmitEvent(session_id, "runtime_finished", std::move(finished));
  co_return ExecutionOutcome{ExecutionOutcome::Kind::kCompleted, ""};
}

boost::asio::awaitable<void> TaskRunner::LeaseRenewLoop(
    std::shared_ptr<ActiveTask> active) {
  const int interval_ms = std::max(10, config_->lease_ttl_ms / 3);
  while (!stopped_ && !active->done && !active->abort_requested) {
    active->renew_timer.expires_after(std::chrono::milliseconds(interval_ms));
    auto [ec] = co_await active->renew_timer.async_wait(
        asio::as_tuple(asio::use_awaitable));
    if (ec || stopped_ || active->done || active->abort_requested) {
      co_return;
    }
    const std::vector<std::int64_t> lease_ids = active->lease_ids;
    for (const std::int64_t lease_id : lease_ids) {
      if (stopped_ || active->done || active->abort_requested) {
        co_return;
      }
      protocol::LeaseRenewRequest request;
      request.lease_id = lease_id;
      request.ttl_ms = config_->lease_ttl_ms;
      auto response = co_await Request(
          "renew", [request](std::string_view correlation_id) {
            return protocol::BuildLeaseRenew(request, correlation_id);
          });
      if (stopped_ || active->done) {
        co_return;
      }
      if (!response.ok()) {
        const std::string code = response.error_code();
        if (code == "lease_not_held" || code == "lease_not_found") {
          json::object failed;
          failed["task_id"] = active->task_id;
          failed["lease_id"] = lease_id;
          failed["code"] = code;
          failed["message"] = response.error();
          EmitEvent(active->session_id, "lease_renew_failed",
                    std::move(failed));
          AbortActive("lease_renew_failed:" + code);
          co_return;
        }
        if (code == "connection_closed") {
          co_return;
        }
        LOG(WARNING) << "lease renew failed: lease_id=" << lease_id
                     << " code=" << code << " message=" << response.error();
        continue;
      }
      auto parsed = protocol::ParseLeaseRenewed(response.value());
      if (!parsed.ok()) {
        LOG(WARNING) << "lease renew response invalid: " << parsed.error();
        continue;
      }
      json::object renewed;
      renewed["task_id"] = active->task_id;
      renewed["lease_id"] = parsed.value().id;
      renewed["expires_at_ms"] = parsed.value().expires_at_ms;
      EmitEvent(active->session_id, "lease_renewed", std::move(renewed));
    }
  }
}

boost::asio::awaitable<void> TaskRunner::BranchProgressLoop(
    std::shared_ptr<ActiveTask> active) {
  const int interval_ms = std::max(50, config_->branch_report_ms);
  while (!stopped_ && !active->done && !active->abort_requested) {
    active->branch_timer.expires_after(std::chrono::milliseconds(interval_ms));
    auto [ec] = co_await active->branch_timer.async_wait(
        asio::as_tuple(asio::use_awaitable));
    if (ec || stopped_ || active->done || active->abort_requested) {
      co_return;
    }
    co_await ReportBranchProgress(active, false);
  }
}

boost::asio::awaitable<void> TaskRunner::ReportBranchProgress(
    std::shared_ptr<ActiveTask> active, bool final_report) {
  if (stopped_ || active->worktree_path.empty()) {
    co_return;
  }
  if (active->done && !final_report) {
    co_return;
  }
  auto control = std::make_shared<OperationControl>();
  active->branch_operation = control;
  if (!final_report && (active->abort_requested || stopped_)) {
    control->Cancel();
  }
  auto head = co_await ReadWorktreeHead(
      &process_executor_, config_->git_command, active->worktree_path,
      control);
  if (active->branch_operation == control) {
    active->branch_operation.reset();
  }
  std::string observed_head;
  if (head.ok) {
    observed_head = head.head_commit;
  } else if (final_report && !active->last_reported_commit.empty()) {
    LOG(WARNING) << "failed to read final branch head, reporting last "
                    "observed commit: "
                 << head.error;
    observed_head = active->last_reported_commit;
  } else {
    if (!stopped_ && !active->done) {
      LOG(WARNING) << "failed to read branch progress: " << head.error;
    }
    co_return;
  }
  if (active->done && !final_report) {
    co_return;
  }
  const std::string previous = active->last_reported_commit;
  const bool changed = observed_head != previous;
  if (!changed && !final_report) {
    co_return;
  }
  active->last_reported_commit = observed_head;
  json::object progress;
  progress["task_id"] = active->task_id;
  progress["repo"] = active->repo;
  progress["branch"] = active->branch;
  progress["head_commit"] = observed_head;
  progress["previous_head"] = previous;
  progress["phase"] = final_report ? "completed" : "observed";
  progress["changed"] = changed;
  EmitEvent(active->session_id, "branch_progress", std::move(progress));
}

boost::asio::awaitable<void> TaskRunner::ReleaseLeases(
    std::shared_ptr<ActiveTask> active) {
  std::vector<std::int64_t> lease_ids;
  lease_ids.swap(active->lease_ids);
  for (const std::int64_t lease_id : lease_ids) {
    if (stopped_) {
      co_return;
    }
    protocol::LeaseReleaseRequest request;
    request.lease_id = lease_id;
    auto response = co_await Request(
        "release", [request](std::string_view correlation_id) {
          return protocol::BuildLeaseRelease(request, correlation_id);
        });
    if (stopped_) {
      co_return;
    }
    if (!response.ok()) {
      LOG(WARNING) << "lease release failed: lease_id=" << lease_id
                   << " code=" << response.error_code()
                   << " message=" << response.error();
      continue;
    }
    auto parsed = protocol::ParseLeaseReleased(response.value());
    if (!parsed.ok()) {
      LOG(WARNING) << "lease release response invalid: " << parsed.error();
      continue;
    }
    json::object released;
    released["task_id"] = active->task_id;
    released["lease_id"] = parsed.value().id;
    released["state"] = parsed.value().state;
    EmitEvent(active->session_id, "lease_released", std::move(released));
  }
}

boost::asio::awaitable<void> TaskRunner::ExecuteTask(
    protocol::TaskInfo task, std::string session_id) {
  auto active = std::make_shared<ActiveTask>(executor_);
  active->task_id = task.id;
  active->session_id = session_id;
  active_task_ = active;
  pending_gate_decisions_.clear();

  ExecutionOutcome outcome = co_await RunTaskStages(active, task);

  active->done = true;
  active->renew_timer.cancel();
  active->branch_timer.cancel();
  if (active->branch_operation != nullptr) {
    active->branch_operation->Cancel();
    active->branch_operation.reset();
  }
  if (active->gate_wait != nullptr) {
    active->gate_wait->timer.cancel();
    active->gate_wait.reset();
  }
  if (active->operation_control != nullptr) {
    active->operation_control->Cancel();
    active->operation_control.reset();
  }
  if (!stopped_ && active->worktree_prepared && active->runtime_started) {
    co_await ReportBranchProgress(active, true);
  }
  if (!stopped_ && outcome.kind == ExecutionOutcome::Kind::kCompleted &&
      active->worktree_prepared && !config_->push_remote.empty()) {
    PushRequest push_request;
    push_request.git_command = config_->git_command;
    push_request.worktree_path = active->worktree_path;
    push_request.remote = config_->push_remote;
    push_request.branch = active->branch;
    push_request.ssh_command = config_->git_ssh_command;
    push_request.ssh_key = config_->git_ssh_key;
    auto push_control = std::make_shared<OperationControl>();
    active->operation_control = push_control;
    auto pushed =
        co_await PushTaskBranch(&process_executor_, push_request, push_control);
    if (active->operation_control == push_control) {
      active->operation_control.reset();
    }
    if (!stopped_) {
      if (pushed.ok) {
        active->last_reported_commit = pushed.head_commit;
        json::object pushed_event;
        pushed_event["task_id"] = task.id;
        pushed_event["repo"] = active->repo;
        pushed_event["branch"] = active->branch;
        pushed_event["remote"] = config_->push_remote;
        pushed_event["head_commit"] = pushed.head_commit;
        EmitEvent(session_id, "branch_pushed", std::move(pushed_event));
      } else {
        const bool aborted =
            active->abort_requested || push_control->cancelled();
        json::object failed_push;
        failed_push["task_id"] = task.id;
        failed_push["repo"] = active->repo;
        failed_push["branch"] = active->branch;
        failed_push["remote"] = config_->push_remote;
        failed_push["head_commit"] = pushed.head_commit;
        failed_push["error"] = pushed.error;
        EmitEvent(session_id, "branch_push_failed", std::move(failed_push));
        outcome.kind = ExecutionOutcome::Kind::kFailed;
        outcome.reason =
            aborted ? (active->abort_reason.empty() ? "operation_cancelled"
                                                    : active->abort_reason)
                    : "push_failed";
      }
    }
  }
  co_await FinishTask(active, task, outcome);
  active_task_.reset();
  pending_gate_decisions_.clear();
}

boost::asio::awaitable<void> TaskRunner::FinishTask(
    std::shared_ptr<ActiveTask> active, const protocol::TaskInfo& task,
    ExecutionOutcome outcome) {
  const std::string& session_id = active->session_id;
  if (!stopped_) {
    if (outcome.kind != ExecutionOutcome::Kind::kHubTerminal &&
        outcome.kind != ExecutionOutcome::Kind::kStopped) {
      co_await ReleaseLeases(active);
    }
    if (!stopped_) {
      if (outcome.kind == ExecutionOutcome::Kind::kCompleted) {
        auto updated = co_await SendTaskUpdate(task.id, "done", session_id);
        if (!stopped_) {
          if (updated.ok()) {
            json::object completed;
            completed["task_id"] = task.id;
            completed["branch"] = task.branch;
            if (!active->last_reported_commit.empty()) {
              completed["head_commit"] = active->last_reported_commit;
            }
            EmitEvent(session_id, "task_completed", std::move(completed));
          } else {
            json::object failed;
            failed["task_id"] = task.id;
            failed["target"] = "done";
            failed["code"] = updated.error_code();
            failed["message"] = updated.error();
            EmitEvent(session_id, "task_update_failed", std::move(failed));
          }
        }
      } else if (outcome.kind == ExecutionOutcome::Kind::kFailed) {
        auto updated = co_await SendTaskUpdate(task.id, "failed", session_id);
        if (!stopped_) {
          if (updated.ok()) {
            json::object failed_event;
            failed_event["task_id"] = task.id;
            failed_event["reason"] = outcome.reason;
            failed_event["branch"] = task.branch;
            if (!active->last_reported_commit.empty()) {
              failed_event["head_commit"] = active->last_reported_commit;
            }
            EmitEvent(session_id, "task_failed", std::move(failed_event));
          } else {
            json::object failed;
            failed["task_id"] = task.id;
            failed["target"] = "failed";
            failed["code"] = updated.error_code();
            failed["message"] = updated.error();
            EmitEvent(session_id, "task_update_failed", std::move(failed));
          }
        }
      }
    }
  }
}

TaskRunner::ExecutionOutcome TaskRunner::ClassifyAttachedState(
    const ActiveTask& active, bool after_wait) {
  if (stopped_) {
    return ExecutionOutcome{ExecutionOutcome::Kind::kStopped,
                            "connection_closed"};
  }
  if (active.abort_requested) {
    return ExecutionOutcome{
        ExecutionOutcome::Kind::kFailed,
        active.abort_reason.empty() ? "attached_task_aborted"
                                    : active.abort_reason};
  }
  if (active.attach_finished) {
    return ExecutionOutcome{ExecutionOutcome::Kind::kCompleted,
                            "session_shutdown"};
  }
  if (after_wait) {
    return ExecutionOutcome{ExecutionOutcome::Kind::kFailed,
                            "attached_session_closed"};
  }
  return ExecutionOutcome{ExecutionOutcome::Kind::kProceed, ""};
}

boost::asio::awaitable<TaskRunner::ExecutionOutcome>
TaskRunner::RunAttachedStages(std::shared_ptr<ActiveTask> active,
                              const protocol::TaskInfo& task) {
  const std::string& session_id = active->session_id;
  auto begun = co_await BeginTaskExecution(active, task);
  if (begun.kind != ExecutionOutcome::Kind::kProceed) {
    co_return begun;
  }
  json::object attached;
  attached["task_id"] = task.id;
  attached["session_id"] = session_id;
  attached["execution_mode"] = task.execution_mode;
  attached["branch"] = task.branch;
  EmitEvent(session_id, "task_attached", std::move(attached));
  auto immediate = ClassifyAttachedState(*active, false);
  if (immediate.kind != ExecutionOutcome::Kind::kProceed) {
    co_return immediate;
  }
  active->attach_timer.expires_at(Clock::time_point::max());
  co_await active->attach_timer.async_wait(asio::as_tuple(asio::use_awaitable));
  co_return ClassifyAttachedState(*active, true);
}

boost::asio::awaitable<void> TaskRunner::ExecuteAttachedTask(
    std::shared_ptr<ActiveTask> active, protocol::TaskInfo task) {
  ExecutionOutcome outcome = co_await RunAttachedStages(active, task);
  active->done = true;
  active->attach_timer.cancel();
  active->renew_timer.cancel();
  if (active->gate_wait != nullptr) {
    active->gate_wait->timer.cancel();
    active->gate_wait.reset();
  }
  co_await FinishTask(active, task, outcome);
  if (active_task_ == active) {
    active_task_.reset();
  }
  pending_gate_decisions_.clear();
}

boost::asio::awaitable<void> TaskRunner::RunLoop() {
  while (!stopped_) {
    if (active_task_ != nullptr || !attach_reservation_session_.empty()) {
      co_await WaitMs(config_->task_poll_ms);
      continue;
    }
    if (config_->runtime_command.empty()) {
      co_await WaitMs(config_->task_poll_ms);
      continue;
    }
    const std::string session_id = MakeSessionId(config_->machine_id);
    protocol::TaskClaimRequest claim;
    claim.session_id = session_id;
    auto response = co_await Request(
        "claim", [claim](std::string_view correlation_id) {
          return protocol::BuildTaskClaim(claim, correlation_id);
        });
    if (stopped_) {
      break;
    }
    if (!response.ok()) {
      const std::string& code = response.error_code();
      if (code == "connection_closed") {
        break;
      }
      if (code != "no_pending_task") {
        LOG(WARNING) << "task claim failed: code=" << code
                     << " message=" << response.error();
      }
      co_await WaitMs(config_->task_poll_ms);
      continue;
    }
    auto parsed = protocol::ParseTaskClaimed(response.value());
    if (!parsed.ok()) {
      LOG(WARNING) << "task claimed response invalid: " << parsed.error();
      co_await WaitMs(config_->task_poll_ms);
      continue;
    }
    protocol::TaskInfo task = std::move(parsed).TakeValue();
    LOG(INFO) << "worker claimed task_id=" << task.id
              << " repo=" << task.repo << " branch=" << task.branch;
    co_await ExecuteTask(std::move(task), session_id);
    if (!stopped_) {
      co_await WaitMs(config_->task_poll_ms);
    }
  }
}

}  // namespace agent_hub::worker
