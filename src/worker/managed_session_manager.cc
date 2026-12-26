#include "worker/managed_session_manager.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/json/array.hpp>
#include <boost/json/object.hpp>
#include <boost/json/value.hpp>
#include <glog/logging.h>

#include "common/crypto.h"
#include "common/result.h"
#include "protocol/messages.h"
#include "worker/acp_client_connection.h"
#include "worker/acp_item_assembler.h"
#include "worker/acp_protocol.h"
#include "worker/acp_runtime_process.h"
#include "worker/process_executor.h"
#include "worker/workspace_manager.h"

namespace agent_hub::worker {
namespace {

namespace asio = boost::asio;
namespace json = boost::json;
using Clock = std::chrono::steady_clock;

std::string GetStringField(const json::object& object, std::string_view key) {
  const json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_string()) {
    return {};
  }
  return std::string(value->as_string());
}

bool GetIntField(const json::object& object, std::string_view key,
                 std::int64_t* out) {
  const json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return false;
  }
  if (value->is_int64()) {
    *out = value->get_int64();
    return true;
  }
  if (value->is_uint64() && value->get_uint64() <=
                                  static_cast<std::uint64_t>(
                                      std::numeric_limits<std::int64_t>::max())) {
    *out = static_cast<std::int64_t>(value->get_uint64());
    return true;
  }
  return false;
}

bool ExtractSessionId(const json::object& params, std::string* out) {
  const std::string session_id = GetStringField(params, "sessionId");
  if (session_id.empty()) {
    return false;
  }
  *out = session_id;
  return true;
}

bool SupportsLoadSession(const json::object& init_result) {
  const json::value* agent_capabilities =
      init_result.if_contains("agentCapabilities");
  if (agent_capabilities == nullptr || !agent_capabilities->is_object()) {
    return false;
  }
  const json::value* load_session =
      agent_capabilities->as_object().if_contains("loadSession");
  return load_session != nullptr && load_session->is_bool() &&
         load_session->get_bool();
}

bool OptionsValid(const json::value& options) {
  if (!options.is_array()) {
    return false;
  }
  for (const json::value& entry : options.get_array()) {
    if (!entry.is_object()) {
      return false;
    }
    if (GetStringField(entry.as_object(), "optionId").empty()) {
      return false;
    }
  }
  return true;
}

std::optional<std::string> SelectAllowOption(const json::array& options) {
  // Prefer an option explicitly marked with an allow kind; fall back to any
  // allow-prefixed option id.
  for (const json::value& entry : options) {
    if (!entry.is_object()) {
      continue;
    }
    const json::object& object = entry.as_object();
    const std::string kind = GetStringField(object, "kind");
    if (kind.rfind("allow", 0) == 0) {
      const std::string option_id = GetStringField(object, "optionId");
      if (!option_id.empty()) {
        return option_id;
      }
    }
  }
  for (const json::value& entry : options) {
    if (!entry.is_object()) {
      continue;
    }
    const std::string option_id =
        GetStringField(entry.as_object(), "optionId");
    if (option_id.rfind("allow", 0) == 0) {
      return option_id;
    }
  }
  return std::nullopt;
}

json::value CancelledPermissionResult() {
  json::object outcome;
  outcome["outcome"] = "cancelled";
  json::object result;
  result["outcome"] = std::move(outcome);
  return json::value(std::move(result));
}

json::value SelectedPermissionResult(std::string_view option_id) {
  json::object outcome;
  outcome["outcome"] = "selected";
  outcome["optionId"] = std::string(option_id);
  json::object result;
  result["outcome"] = std::move(outcome);
  return json::value(std::move(result));
}

std::string BuildRiskReason(const json::object& tool_call) {
  const std::string title = GetStringField(tool_call, "title");
  if (!title.empty()) {
    return "tool call permission: " + title.substr(0, 400);
  }
  const std::string kind = GetStringField(tool_call, "kind");
  if (!kind.empty()) {
    return "tool call permission: " + kind;
  }
  return "tool call requires permission";
}

struct RpcWaitState {
  AcpClientConnection::Response response;
  asio::steady_timer timer;
  bool done = false;

  RpcWaitState(asio::any_io_executor executor) : timer(std::move(executor)) {}
};

asio::awaitable<AcpClientConnection::Response> RequestAwait(
    asio::any_io_executor executor,
    std::shared_ptr<AcpClientConnection> connection, std::string method,
    json::value params, int timeout_ms) {
  AcpClientConnection::Response response;
  if (connection == nullptr || connection->IsClosed()) {
    response.transport_closed = true;
    response.failure_code = "transport_closed";
    response.failure_message = "ACP connection is closed";
    co_return response;
  }
  auto state = std::make_shared<RpcWaitState>(executor);
  state->timer.expires_at(Clock::time_point::max());
  const bool sent = connection->Request(
      std::move(method), std::move(params), timeout_ms,
      [state](AcpClientConnection::Response result) {
        state->response = std::move(result);
        state->done = true;
        state->timer.cancel();
      });
  if (!sent) {
    response.transport_closed = true;
    response.failure_code = "transport_closed";
    response.failure_message = "failed to send ACP request";
    co_return response;
  }
  if (!state->done) {
    co_await state->timer.async_wait(
        asio::as_tuple(asio::use_awaitable));
  }
  co_return state->response;
}

}  // namespace

class ManagedSessionHost
    : public std::enable_shared_from_this<ManagedSessionHost> {
 public:
  ManagedSessionHost(asio::any_io_executor executor, const WorkerConfig* config,
                     ManagedSessionManager::Transport transport,
                     Spool* item_outbox,
                     protocol::ManagedSessionCreateRequest request)
      : executor_(std::move(executor)),
        config_(config),
        transport_(std::move(transport)),
        item_outbox_(item_outbox),
        request_(std::move(request)),
        process_executor_(executor_) {}

  ~ManagedSessionHost() {
    if (connection_ != nullptr && !closed_) {
      connection_->Shutdown();
    }
  }

  asio::awaitable<common::Result<protocol::ManagedSessionCreated>>
  Initialize() {
    if (config_ == nullptr) {
      co_return common::Result<protocol::ManagedSessionCreated>::Failure(
          "runtime_unavailable", "worker configuration is unavailable");
    }
    if (request_.workspace_kind == "git") {
      auto repo_it = config_->repos.find(request_.repo);
      if (repo_it == config_->repos.end()) {
        co_return common::Result<protocol::ManagedSessionCreated>::Failure(
            "repository_unavailable", "repository is not configured");
      }
      repo_path_ = repo_it->second;
    }
    auto runtime_it = config_->acp_runtimes.find(request_.runtime);
    if (runtime_it == config_->acp_runtimes.end()) {
      co_return common::Result<protocol::ManagedSessionCreated>::Failure(
          "runtime_unavailable", "runtime is not configured");
    }
    runtime_config_ = runtime_it->second;

    ManagedWorkspaceSpec spec;
    spec.kind = request_.workspace_kind;
    spec.workspace_id = request_.workspace_id;
    spec.machine_id = config_->machine_id;
    spec.repo_name = request_.repo;
    spec.repo_path = repo_path_;
    spec.base_ref = request_.base_ref;
    spec.branch = request_.branch;
    spec.worktree_root = config_->worktree_root;
    spec.git_command = config_->git_command;
    auto workspace = co_await PrepareManagedWorkspace(&process_executor_, spec);
    if (!workspace.ok) {
      co_return common::Result<protocol::ManagedSessionCreated>::Failure(
          workspace.error_code.empty() ? "workspace_not_ready"
                                       : workspace.error_code,
          workspace.error);
    }
    workspace_path_ = workspace.path;

    auto weak_self = weak_from_this();
    AcpItemAssembler::Callbacks assembler_callbacks;
    assembler_callbacks.upsert = [weak_self](const protocol::SessionItem& item) {
      if (auto self = weak_self.lock()) {
        self->EmitItemUpsert(item);
      }
    };
    assembler_callbacks.delta = [weak_self](const protocol::SessionDelta& delta) {
      if (auto self = weak_self.lock()) {
        self->EmitDelta(delta);
      }
    };
    assembler_ = std::make_unique<AcpItemAssembler>(
        request_.session_id, std::move(assembler_callbacks));

    AcpClientConnection::Callbacks connection_callbacks;
    connection_callbacks.on_notification = [weak_self](
                                               const acp::Frame& frame) {
      if (auto self = weak_self.lock()) {
        self->OnNotification(frame);
      }
    };
    connection_callbacks.on_request = [weak_self](const acp::Frame& frame) {
      if (auto self = weak_self.lock()) {
        self->OnRuntimeRequest(frame);
      }
    };
    connection_callbacks.on_closed = [weak_self](std::string_view reason,
                                                 std::string_view message) {
      if (auto self = weak_self.lock()) {
        self->OnConnectionClosed(reason, message);
      }
    };
    connection_ = std::make_shared<AcpClientConnection>(
        executor_, std::move(connection_callbacks));
    std::string error;
    if (!connection_->StartRuntime(runtime_config_.resolved_command,
                                   runtime_config_.args, workspace_path_,
                                   &error)) {
      connection_.reset();
      assembler_.reset();
      co_return common::Result<protocol::ManagedSessionCreated>::Failure(
          "runtime_unavailable", error);
    }

    json::object capabilities;
    json::object fs;
    fs["readTextFile"] = false;
    fs["writeTextFile"] = false;
    capabilities["fs"] = std::move(fs);
    capabilities["terminal"] = false;
    json::object init_params;
    init_params["protocolVersion"] = protocol::kAcpProtocolVersion;
    init_params["clientCapabilities"] = std::move(capabilities);
    auto init_response = co_await RequestAwait(
        executor_, connection_, "initialize", json::value(std::move(init_params)),
        10000);
    if (!init_response.ok) {
      FailAndShutdown();
      co_return common::Result<protocol::ManagedSessionCreated>::Failure(
          "runtime_unavailable", DescribeRpcFailure(init_response));
    }
    if (!init_response.result.is_object()) {
      FailAndShutdown();
      co_return common::Result<protocol::ManagedSessionCreated>::Failure(
          "runtime_unavailable", "initialize result is not an object");
    }
    const json::object& init_result = init_response.result.as_object();
    std::int64_t runtime_protocol = 0;
    if (!GetIntField(init_result, "protocolVersion", &runtime_protocol) ||
        runtime_protocol != protocol::kAcpProtocolVersion) {
      FailAndShutdown();
      co_return common::Result<protocol::ManagedSessionCreated>::Failure(
          "runtime_unavailable", "runtime protocol version mismatch");
    }
    if (const json::value* agent_info = init_result.if_contains("agentInfo")) {
      if (agent_info->is_object()) {
        agent_name_ = GetStringField(agent_info->as_object(), "name");
        agent_version_ = GetStringField(agent_info->as_object(), "version");
      }
    }

    const bool resume_history = !request_.resume_history_session_id.empty();
    if (resume_history) {
      if (!SupportsLoadSession(init_result)) {
        FailAndShutdown();
        co_return common::Result<protocol::ManagedSessionCreated>::Failure(
            "capability_not_supported",
            "runtime does not advertise ACP session/load");
      }
      json::object load_params;
      load_params["sessionId"] = request_.resume_history_session_id;
      load_params["cwd"] = workspace_path_;
      load_params["mcpServers"] = json::array();
      suppress_notifications_ = true;
      auto load_response = co_await RequestAwait(
          executor_, connection_, "session/load",
          json::value(std::move(load_params)), 10000);
      if (!load_response.ok) {
        FailAndShutdown();
        std::string failure_code = "history_unavailable";
        if (load_response.failure_code == "rpc_error") {
          if (load_response.error_code == -32601) {
            failure_code = "capability_not_supported";
          } else if (load_response.error_code == -32602 &&
                     load_response.error_message.find("Unknown sessionId") !=
                         std::string::npos) {
            failure_code = "history_not_found";
          }
        }
        co_return common::Result<protocol::ManagedSessionCreated>::Failure(
            failure_code, DescribeRpcFailure(load_response));
      }
      if (!load_response.result.is_object()) {
        FailAndShutdown();
        co_return common::Result<protocol::ManagedSessionCreated>::Failure(
            "history_unavailable", "session/load result is not an object");
      }
      native_session_id_ = request_.resume_history_session_id;
      // Replayed transcript updates from session/load are not new hub
      // conversation items; only updates emitted after load are recorded.
      suppress_notifications_ = false;
      pending_notifications_.clear();
    } else {
      json::object new_params;
      new_params["cwd"] = workspace_path_;
      new_params["mcpServers"] = json::array();
      auto new_response = co_await RequestAwait(
          executor_, connection_, "session/new",
          json::value(std::move(new_params)), 10000);
      if (!new_response.ok) {
        FailAndShutdown();
        co_return common::Result<protocol::ManagedSessionCreated>::Failure(
            "runtime_unavailable", DescribeRpcFailure(new_response));
      }
      if (!new_response.result.is_object()) {
        FailAndShutdown();
        co_return common::Result<protocol::ManagedSessionCreated>::Failure(
            "runtime_unavailable", "session/new result is not an object");
      }
      native_session_id_ =
          GetStringField(new_response.result.as_object(), "sessionId");
      if (native_session_id_.empty()) {
        FailAndShutdown();
        co_return common::Result<protocol::ManagedSessionCreated>::Failure(
            "runtime_unavailable", "session/new did not return sessionId");
      }
    }

    state_ = "idle";
    if (!resume_history) {
      for (const BufferedNotification& buffered : pending_notifications_) {
        if (buffered.session_id == native_session_id_ &&
            buffered.update.is_object()) {
          assembler_->ApplyUpdate("", buffered.update);
        }
      }
      pending_notifications_.clear();
    }

    protocol::ManagedSessionCreated result;
    result.session_id = request_.session_id;
    result.workspace_id = request_.workspace_id;
    result.workspace_kind = request_.workspace_kind;
    result.repo = request_.repo;
    result.base_ref = request_.base_ref;
    result.branch = workspace.branch;
    result.head_commit = workspace.head_commit;
    result.runtime = request_.runtime;
    result.runtime_protocol_version = protocol::kAcpProtocolVersion;
    result.agent_name = agent_name_;
    result.agent_version = agent_version_;
    co_return common::Result<protocol::ManagedSessionCreated>::Success(
        std::move(result));
  }

  common::Result<protocol::ManagedSessionActionAccepted> Prompt(
      const protocol::ManagedSessionPromptRequest& request) {
    if (shutting_down_ || closed_ || connection_ == nullptr ||
        connection_->IsClosed()) {
      return common::Result<protocol::ManagedSessionActionAccepted>::Failure(
          "runtime_lost", "runtime is not running");
    }
    if (state_ == "running" || state_ == "waiting_gate" ||
        !active_turn_id_.empty()) {
      return common::Result<protocol::ManagedSessionActionAccepted>::Failure(
          "session_busy", "session already has an active turn");
    }
    if (state_ != "idle") {
      return common::Result<protocol::ManagedSessionActionAccepted>::Failure(
          "invalid_state", "session is " + state_);
    }
    json::object content;
    content["type"] = "text";
    content["text"] = request.prompt;
    json::array prompt_blocks;
    prompt_blocks.push_back(json::value(std::move(content)));
    json::object params;
    params["sessionId"] = native_session_id_;
    params["prompt"] = std::move(prompt_blocks);
    const std::string turn_id = request.turn_id;
    auto weak_self = weak_from_this();
    const bool sent = connection_->Request(
        "session/prompt", json::value(std::move(params)), 0,
        [weak_self, turn_id](AcpClientConnection::Response response) {
          if (auto self = weak_self.lock()) {
            self->OnPromptResponse(turn_id, std::move(response));
          }
        });
    if (!sent) {
      return common::Result<protocol::ManagedSessionActionAccepted>::Failure(
          "runtime_lost", "failed to send prompt to runtime");
    }
    active_turn_id_ = turn_id;
    turn_finalized_ = false;
    state_ = "running";
    assembler_->BeginTurn(turn_id, request.prompt);
    protocol::ManagedSessionActionAccepted accepted;
    accepted.session_id = request.session_id;
    accepted.turn_id = turn_id;
    return common::Result<protocol::ManagedSessionActionAccepted>::Success(
        std::move(accepted));
  }

  common::Result<protocol::ManagedSessionActionAccepted> Cancel(
      const protocol::ManagedSessionCancelRequest& request) {
    protocol::ManagedSessionActionAccepted accepted;
    accepted.session_id = request.session_id;
    accepted.turn_id = active_turn_id_;
    if (state_ == "idle" || state_ == "lost" || state_ == "closed" ||
        state_ == "failed" || active_turn_id_.empty()) {
      return common::Result<protocol::ManagedSessionActionAccepted>::Success(
          std::move(accepted));
    }
    if (!request.turn_id.empty() && request.turn_id != active_turn_id_) {
      return common::Result<protocol::ManagedSessionActionAccepted>::Failure(
          "invalid_state", "turn is not active");
    }
    if (shutting_down_ || connection_ == nullptr ||
        connection_->IsClosed()) {
      return common::Result<protocol::ManagedSessionActionAccepted>::Success(
          std::move(accepted));
    }
    json::object params;
    params["sessionId"] = native_session_id_;
    if (!connection_->Notify("session/cancel", json::value(std::move(params)))) {
      LOG(WARNING) << "managed session cancel notification failed: session="
                   << request_.session_id;
    }
    CancelPendingPermissions();
    accepted.turn_id = active_turn_id_;
    return common::Result<protocol::ManagedSessionActionAccepted>::Success(
        std::move(accepted));
  }

  asio::awaitable<common::Result<protocol::ManagedSessionClosed>> CloseAsync() {
    protocol::ManagedSessionClosed closed;
    closed.session_id = request_.session_id;
    if (closed_) {
      co_return common::Result<protocol::ManagedSessionClosed>::Success(
          std::move(closed));
    }
    const bool was_terminal =
        state_ == "lost" || state_ == "failed";
    closing_ = true;
    if (connection_ != nullptr && !connection_->IsClosed() && !was_terminal) {
      if (!active_turn_id_.empty() && !turn_finalized_) {
        json::object cancel_params;
        cancel_params["sessionId"] = native_session_id_;
        connection_->Notify("session/cancel",
                            json::value(std::move(cancel_params)));
        CancelPendingPermissions();
      }
      json::object close_params;
      close_params["sessionId"] = native_session_id_;
      auto close_response = co_await RequestAwait(
          executor_, connection_, "session/close",
          json::value(std::move(close_params)), 3000);
      if (!close_response.ok) {
        LOG(WARNING) << "managed session close request did not complete: "
                     << request_.session_id << " error="
                     << DescribeRpcFailure(close_response);
      }
    }
    if (!active_turn_id_.empty() && !turn_finalized_) {
      FinalizeTurn(active_turn_id_, "cancelled", "", "", false);
    }
    CancelPendingPermissions();
    if (connection_ != nullptr) {
      connection_->Shutdown();
    }
    state_ = "closed";
    closed_ = true;
    closing_ = false;
    co_return common::Result<protocol::ManagedSessionClosed>::Success(
        std::move(closed));
  }

  void OnGateDecision(const protocol::GateInfo& gate) {
    auto bound = gate_permissions_.find(gate.id);
    if (bound == gate_permissions_.end()) {
      return;
    }
    const std::string permission_id = bound->second;
    gate_permissions_.erase(bound);
    auto pending_it = pending_permissions_.find(permission_id);
    if (pending_it == pending_permissions_.end()) {
      return;
    }
    PendingPermission pending = std::move(pending_it->second);
    pending_permissions_.erase(pending_it);
    const bool approved = gate.state == "approved";
    RespondPermission(pending, approved);
    if (!closing_ && !closed_ && !shutting_down_ &&
        state_ == "waiting_gate" && pending_permissions_.empty()) {
      state_ = active_turn_id_.empty() ? "idle" : "running";
    }
  }

  void ShutdownNow() {
    if (closing_ && closed_) {
      return;
    }
    shutting_down_ = true;
    closing_ = true;
    if (!active_turn_id_.empty() && !turn_finalized_) {
      if (assembler_ != nullptr) {
        assembler_->AddError(active_turn_id_, "runtime_lost",
                             "worker connection closed");
      }
      FinalizeTurn(active_turn_id_, "runtime_lost", "runtime_lost",
                   "worker connection closed", false);
    }
    pending_permissions_.clear();
    gate_permissions_.clear();
    pending_notifications_.clear();
    if (connection_ != nullptr) {
      connection_->Shutdown();
    }
    closed_ = true;
    state_ = "lost";
  }

 private:
  struct BufferedNotification {
    std::string session_id;
    json::value update;
  };

  struct PendingPermission {
    json::value request_id;
    json::array options;
  };

  void FailAndShutdown() {
    if (connection_ != nullptr) {
      connection_->Shutdown();
      connection_.reset();
    }
    assembler_.reset();
    suppress_notifications_ = false;
    pending_notifications_.clear();
    state_ = "failed";
  }

  std::string DescribeRpcFailure(
      const AcpClientConnection::Response& response) const {
    if (response.timed_out) {
      return "runtime request timed out";
    }
    if (response.failure_code == "rpc_error") {
      return "runtime rejected request (" +
             std::to_string(response.error_code) + "): " +
             response.error_message;
    }
    if (!response.failure_message.empty()) {
      return response.failure_message;
    }
    return "runtime request failed";
  }

  void EmitItemUpsert(const protocol::SessionItem& item) {
    if (item_outbox_ == nullptr) {
      LOG(WARNING) << "managed session item outbox is unavailable";
      return;
    }
    const json::object item_json = protocol::SessionItemToJson(item);
    auto appended = item_outbox_->Append(
        request_.session_id, "item_upsert", json::value(item_json));
    if (!appended.ok()) {
      LOG(WARNING) << "managed session item outbox append failed: session="
                   << request_.session_id << " error=" << appended.error();
      return;
    }
    protocol::SessionItemUpsert upsert;
    upsert.session_id = request_.session_id;
    upsert.outbox_seq = appended.value().seq;
    upsert.item = item;
    if (transport_.send_frame) {
      transport_.send_frame(protocol::BuildSessionItemUpsert(upsert));
    }
  }

  void EmitDelta(const protocol::SessionDelta& delta) {
    if (transport_.send_frame) {
      transport_.send_frame(protocol::BuildSessionDelta(delta));
    }
  }

  void OnNotification(const acp::Frame& frame) {
    if (!frame.has_params || !frame.params.is_object()) {
      return;
    }
    const json::object& params = frame.params.as_object();
    std::string session_id;
    if (!ExtractSessionId(params, &session_id)) {
      return;
    }
    const json::value* update = params.if_contains("update");
    if (update == nullptr || !update->is_object()) {
      return;
    }
    if (suppress_notifications_) {
      return;
    }
    if (native_session_id_.empty()) {
      pending_notifications_.push_back(BufferedNotification{session_id, *update});
      return;
    }
    if (session_id != native_session_id_) {
      LOG(WARNING) << "ignored session/update for unknown runtime session";
      return;
    }
    if (shutting_down_ || closed_ || assembler_ == nullptr) {
      return;
    }
    assembler_->ApplyUpdate(active_turn_id_, *update);
  }

  void OnRuntimeRequest(const acp::Frame& frame) {
    if (connection_ == nullptr) {
      return;
    }
    if (frame.method != "session/request_permission") {
      connection_->SendError(frame.id, acp::kErrMethodNotFound,
                             "method not found");
      return;
    }
    if (!frame.has_params || !frame.params.is_object()) {
      connection_->SendError(frame.id, acp::kErrInvalidParams,
                             "permission params must be an object");
      return;
    }
    const json::object& params = frame.params.as_object();
    std::string session_id;
    if (!ExtractSessionId(params, &session_id)) {
      connection_->SendError(frame.id, acp::kErrInvalidParams,
                             "sessionId is required");
      return;
    }
    if (!native_session_id_.empty() && session_id != native_session_id_) {
      LOG(WARNING) << "ignored permission request for unknown runtime session";
      return;
    }
    const json::value* tool_call = params.if_contains("toolCall");
    const json::value* options = params.if_contains("options");
    if (tool_call == nullptr || !tool_call->is_object() || options == nullptr ||
        !OptionsValid(*options)) {
      connection_->SendError(frame.id, acp::kErrInvalidParams,
                             "invalid permission request");
      return;
    }
    if (shutting_down_ || closing_ || closed_ || connection_->IsClosed()) {
      connection_->SendResult(frame.id, CancelledPermissionResult());
      return;
    }
    auto weak_self = weak_from_this();
    const std::string permission_id =
        "perm-" + std::to_string(++permission_counter_);
    PendingPermission pending;
    pending.request_id = frame.id;
    pending.options = options->get_array();
    pending_permissions_[permission_id] = std::move(pending);

    protocol::PermissionRequest request;
    request.session_id = request_.session_id;
    request.permission_id = permission_id;
    request.tool_call = tool_call->as_object();
    request.options = options->get_array();
    request.risk_reason = BuildRiskReason(tool_call->as_object());
    const std::string correlation_id =
        "perm-" + request_.session_id + "-" + permission_id + "-" +
        common::RandomHex(4);
    const std::string wire =
        protocol::BuildPermissionRequestFrame(request, correlation_id);
    if (!transport_.send_request) {
      auto it = pending_permissions_.find(permission_id);
      if (it != pending_permissions_.end()) {
        PendingPermission failed = std::move(it->second);
        pending_permissions_.erase(it);
        RespondPermission(failed, false);
      }
      return;
    }
    transport_.send_request(
        wire, correlation_id,
        [weak_self, permission_id](common::Result<json::object> response) {
          if (auto self = weak_self.lock()) {
            self->OnPermissionGateResponse(permission_id, std::move(response));
          }
        });
  }

  void OnPermissionGateResponse(
      const std::string& permission_id,
      common::Result<json::object> response) {
    auto pending_it = pending_permissions_.find(permission_id);
    if (pending_it == pending_permissions_.end()) {
      return;
    }
    if (shutting_down_ || closed_) {
      return;
    }
    if (!response.ok()) {
      PendingPermission pending = std::move(pending_it->second);
      pending_permissions_.erase(pending_it);
      LOG(WARNING) << "permission gate request failed: session="
                   << request_.session_id << " error=" << response.error();
      RespondPermission(pending, false);
      return;
    }
    auto parsed = protocol::ParseGatePending(response.value());
    if (!parsed.ok() || parsed.value().session_id != request_.session_id) {
      PendingPermission pending = std::move(pending_it->second);
      pending_permissions_.erase(pending_it);
      RespondPermission(pending, false);
      return;
    }
    protocol::GateInfo gate = std::move(parsed).TakeValue();
    gate_permissions_[gate.id] = permission_id;
    if (closing_ || closed_) {
      return;
    }
    if (!active_turn_id_.empty()) {
      state_ = "waiting_gate";
    }
    if (gate.state != "pending") {
      OnGateDecision(gate);
    }
  }

  void RespondPermission(const PendingPermission& pending, bool approved) {
    if (connection_ == nullptr || connection_->IsClosed()) {
      return;
    }
    if (!approved) {
      connection_->SendResult(pending.request_id,
                              CancelledPermissionResult());
      return;
    }
    const std::optional<std::string> option =
        SelectAllowOption(pending.options);
    if (!option.has_value()) {
      connection_->SendResult(pending.request_id,
                              CancelledPermissionResult());
      return;
    }
    connection_->SendResult(pending.request_id,
                            SelectedPermissionResult(*option));
  }

  void CancelPendingPermissions() {
    if (connection_ == nullptr || connection_->IsClosed()) {
      pending_permissions_.clear();
      gate_permissions_.clear();
      return;
    }
    for (auto& [permission_id, pending] : pending_permissions_) {
      (void)permission_id;
      connection_->SendResult(pending.request_id,
                              CancelledPermissionResult());
    }
    pending_permissions_.clear();
    gate_permissions_.clear();
  }

  void OnPromptResponse(const std::string& turn_id,
                        AcpClientConnection::Response response) {
    if (shutting_down_ || closed_ || turn_finalized_ ||
        active_turn_id_ != turn_id) {
      return;
    }
    if (response.transport_closed || response.protocol_error) {
      return;
    }
    if (!response.ok) {
      const std::string message =
          response.failure_code == "rpc_error"
              ? (response.error_message.empty() ? "runtime rejected prompt"
                                                : response.error_message)
              : DescribeRpcFailure(response);
      if (assembler_ != nullptr) {
        assembler_->AddError(turn_id, "acp_error", message);
      }
      FinalizeTurn(turn_id, "error", "acp_error", message, false);
      return;
    }
    if (!response.result.is_object()) {
      if (assembler_ != nullptr) {
        assembler_->AddError(turn_id, "invalid_runtime_response",
                             "prompt result is not an object");
      }
      FinalizeTurn(turn_id, "error", "invalid_runtime_response",
                   "prompt result is not an object", false);
      return;
    }
    std::string stop_reason =
        GetStringField(response.result.as_object(), "stopReason");
    if (stop_reason.empty()) {
      stop_reason = "end_turn";
    }
    if (stop_reason.size() > 64) {
      stop_reason.resize(64);
    }
    FinalizeTurn(turn_id, stop_reason, "", "", false);
  }

  void FinalizeTurn(const std::string& turn_id, std::string_view stop_reason,
                    std::string_view error_code,
                    std::string_view error_message, bool emit_lost) {
    if (turn_finalized_) {
      return;
    }
    turn_finalized_ = true;
    if (assembler_ != nullptr) {
      assembler_->FinishTurn(turn_id, stop_reason, error_code, error_message);
    }
    protocol::SessionTurnCompleted completed;
    completed.session_id = request_.session_id;
    completed.turn_id = turn_id;
    completed.stop_reason = std::string(stop_reason);
    completed.error_code = std::string(error_code);
    completed.error_message = std::string(error_message);
    if (transport_.send_frame) {
      transport_.send_frame(protocol::BuildSessionTurnCompleted(completed));
    }
    pending_permissions_.clear();
    gate_permissions_.clear();
    active_turn_id_.clear();
    if (stop_reason == "runtime_lost") {
      state_ = "lost";
      if (emit_lost && transport_.send_frame) {
        protocol::SessionLost lost;
        lost.session_id = request_.session_id;
        lost.reason = std::string(error_code.empty() ? "runtime_lost"
                                                     : error_code);
        lost.message = std::string(error_message);
        transport_.send_frame(protocol::BuildSessionLost(lost));
      }
    } else if (!closing_ && !closed_) {
      state_ = "idle";
    }
  }

  void OnConnectionClosed(std::string_view reason, std::string_view message) {
    if (shutting_down_ || closing_ || closed_ || state_ == "lost" ||
        state_ == "closed" || state_ == "failed" ||
        state_ == "provisioning") {
      return;
    }
    const std::string text(message);
    const std::string cause = reason.empty() ? "runtime_exited"
                                             : std::string(reason);
    if (!active_turn_id_.empty() && !turn_finalized_) {
      if (assembler_ != nullptr) {
        assembler_->AddError(active_turn_id_, "runtime_lost", text);
      }
      FinalizeTurn(active_turn_id_, "runtime_lost", "runtime_lost", text,
                   true);
    } else {
      state_ = "lost";
      if (transport_.send_frame) {
        protocol::SessionLost lost;
        lost.session_id = request_.session_id;
        lost.reason = cause;
        lost.message = text;
        transport_.send_frame(protocol::BuildSessionLost(lost));
      }
    }
  }

  asio::any_io_executor executor_;
  const WorkerConfig* config_ = nullptr;
  ManagedSessionManager::Transport transport_;
  Spool* item_outbox_ = nullptr;
  protocol::ManagedSessionCreateRequest request_;
  ProcessExecutor process_executor_;
  AcpRuntimeConfig runtime_config_;
  std::string repo_path_;
  std::string workspace_path_;
  std::string native_session_id_;
  std::string agent_name_;
  std::string agent_version_;
  std::unique_ptr<AcpItemAssembler> assembler_;
  std::shared_ptr<AcpClientConnection> connection_;
  std::string state_ = "provisioning";
  std::string active_turn_id_;
  bool turn_finalized_ = false;
  bool closing_ = false;
  bool closed_ = false;
  bool shutting_down_ = false;
  bool suppress_notifications_ = false;
  std::vector<BufferedNotification> pending_notifications_;
  std::map<std::string, PendingPermission> pending_permissions_;
  std::map<std::int64_t, std::string> gate_permissions_;
  int permission_counter_ = 0;
};

ManagedSessionManager::ManagedSessionManager(Executor executor,
                                             const WorkerConfig* config,
                                             Spool* item_outbox,
                                             Transport transport)
    : executor_(std::move(executor)),
      config_(config),
      item_outbox_(item_outbox),
      transport_(std::move(transport)) {}

ManagedSessionManager::~ManagedSessionManager() {
  if (!shutting_down_) {
    ShutdownNow();
  }
}

void ManagedSessionManager::CreateSession(
    const protocol::ManagedSessionCreateRequest& request,
    CreateCompletion complete) {
  if (shutting_down_) {
    if (complete) {
      complete(common::Result<protocol::ManagedSessionCreated>::Failure(
          "connection_closed", "worker connection is closing"));
    }
    return;
  }
  if (sessions_.contains(request.session_id)) {
    if (complete) {
      complete(common::Result<protocol::ManagedSessionCreated>::Failure(
          "invalid_state", "managed session already exists"));
    }
    return;
  }
  auto host = std::make_shared<ManagedSessionHost>(
      executor_, config_, transport_, item_outbox_, request);
  const std::string session_id = request.session_id;
  sessions_[session_id] = host;
  auto self = shared_from_this();
  asio::co_spawn(
      executor_,
      [self, host, session_id, complete = std::move(complete)]() mutable
          -> asio::awaitable<void> {
        auto result = co_await host->Initialize();
        if (!result.ok()) {
          auto it = self->sessions_.find(session_id);
          if (it != self->sessions_.end() && it->second == host) {
            self->sessions_.erase(it);
          }
          host->ShutdownNow();
        }
        if (complete) {
          complete(std::move(result));
        }
      },
      asio::detached);
}

void ManagedSessionManager::Prompt(
    const protocol::ManagedSessionPromptRequest& request,
    PromptCompletion complete) {
  auto it = sessions_.find(request.session_id);
  if (it == sessions_.end() || it->second == nullptr) {
    if (complete) {
      complete(common::Result<protocol::ManagedSessionActionAccepted>::Failure(
          "session_not_found", "managed session not found"));
    }
    return;
  }
  auto result = it->second->Prompt(request);
  if (complete) {
    complete(std::move(result));
  }
}

void ManagedSessionManager::Cancel(
    const protocol::ManagedSessionCancelRequest& request,
    CancelCompletion complete) {
  auto it = sessions_.find(request.session_id);
  if (it == sessions_.end() || it->second == nullptr) {
    if (complete) {
      complete(common::Result<protocol::ManagedSessionActionAccepted>::Failure(
          "session_not_found", "managed session not found"));
    }
    return;
  }
  auto result = it->second->Cancel(request);
  if (complete) {
    complete(std::move(result));
  }
}

void ManagedSessionManager::Close(const protocol::ManagedSessionCloseRequest& request,
                                  CloseCompletion complete) {
  auto it = sessions_.find(request.session_id);
  if (it == sessions_.end() || it->second == nullptr) {
    if (complete) {
      complete(common::Result<protocol::ManagedSessionClosed>::Failure(
          "session_not_found", "managed session not found"));
    }
    return;
  }
  auto host = it->second;
  const std::string session_id = request.session_id;
  auto self = shared_from_this();
  asio::co_spawn(
      executor_,
      [self, host, session_id, complete = std::move(complete)]() mutable
          -> asio::awaitable<void> {
        auto result = co_await host->CloseAsync();
        auto it = self->sessions_.find(session_id);
        if (it != self->sessions_.end() && it->second == host) {
          self->sessions_.erase(it);
        }
        if (complete) {
          complete(std::move(result));
        }
      },
      asio::detached);
}

void ManagedSessionManager::OnGateDecision(const protocol::GateInfo& gate) {
  auto it = sessions_.find(gate.session_id);
  if (it == sessions_.end() || it->second == nullptr) {
    return;
  }
  it->second->OnGateDecision(gate);
}

void ManagedSessionManager::OnItemAck(const protocol::SessionItemAck& ack) {
  if (item_outbox_ != nullptr) {
    item_outbox_->Acknowledge(ack.session_id, ack.acked_outbox_seq);
  }
}

void ManagedSessionManager::ShutdownNow() {
  if (shutting_down_) {
    return;
  }
  shutting_down_ = true;
  auto sessions = std::move(sessions_);
  sessions_.clear();
  for (auto& [session_id, host] : sessions) {
    (void)session_id;
    if (host != nullptr) {
      host->ShutdownNow();
    }
  }
  transport_.send_frame = nullptr;
  transport_.send_request = nullptr;
}

}  // namespace agent_hub::worker
