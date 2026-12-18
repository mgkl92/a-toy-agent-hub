#include "protocol/messages.h"

#include <boost/json.hpp>
#include <boost/system/error_code.hpp>

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/strings.h"

namespace agent_hub::protocol {
namespace {

using JsonResult = common::Result<boost::json::value>;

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

common::Result<std::vector<std::string>> GetStringArrayField(
    const boost::json::object& object, std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return common::Result<std::vector<std::string>>::Failure(
        "missing array field: " + std::string(key));
  }
  if (!value->is_array()) {
    return common::Result<std::vector<std::string>>::Failure(
        "field is not an array: " + std::string(key));
  }
  std::vector<std::string> values;
  for (const boost::json::value& item : value->get_array()) {
    if (!item.is_string()) {
      return common::Result<std::vector<std::string>>::Failure(
          std::string(key) + " entries must be strings");
    }
    values.emplace_back(item.as_string());
  }
  return common::Result<std::vector<std::string>>::Success(
      std::move(values));
}

common::Result<boost::json::object> GetObjectField(
    const boost::json::object& message, std::string_view key) {
  const boost::json::value* value = message.if_contains(key);
  if (value == nullptr) {
    return common::Result<boost::json::object>::Failure(
        "missing object field: " + std::string(key));
  }
  if (!value->is_object()) {
    return common::Result<boost::json::object>::Failure(
        "field is not an object: " + std::string(key));
  }
  return common::Result<boost::json::object>::Success(value->as_object());
}

void SetCorrelationId(boost::json::object* object,
                      std::string_view correlation_id) {
  if (!correlation_id.empty()) {
    (*object)[kCorrelationIdField] = correlation_id;
  }
}

common::Result<std::int64_t> GetPositiveInt64Field(
    const boost::json::object& object, std::string_view key) {
  auto value = GetInt64Field(object, key);
  if (!value.ok()) {
    return common::Result<std::int64_t>::Failure(value.error());
  }
  if (value.value() < 1) {
    return common::Result<std::int64_t>::Failure(std::string(key) +
                                                 " must be >= 1");
  }
  return value;
}

std::string BuildRecordFrame(std::string_view type, std::string_view field,
                             const boost::json::object& record,
                             std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = type;
  object[field] = record;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildIdNotification(std::string_view type, std::string_view field,
                                std::int64_t id) {
  boost::json::object object;
  object["type"] = type;
  object[field] = id;
  return SerializeJson(object);
}

}  // namespace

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

namespace {
common::Result<std::string> GetOptionalStringField(
    const boost::json::object& object, std::string_view key) {
  if (object.if_contains(key) == nullptr) {
    return common::Result<std::string>::Success({});
  }
  return GetStringField(object, key);
}

common::Result<bool> GetBoolField(const boost::json::object& object,
                                  std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return common::Result<bool>::Failure("missing bool field: " +
                                         std::string(key));
  }
  if (!value->is_bool()) {
    return common::Result<bool>::Failure("field is not a bool: " +
                                         std::string(key));
  }
  return common::Result<bool>::Success(value->get_bool());
}
}  // namespace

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
          static_cast<std::uint64_t>(
              std::numeric_limits<std::int64_t>::max())) {
    return common::Result<std::int64_t>::Success(
        static_cast<std::int64_t>(value->get_uint64()));
  }
  return common::Result<std::int64_t>::Failure("field is not an integer: " +
                                               std::string(key));
}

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
  if (const boost::json::value* cursors =
          message.if_contains("resume_cursors")) {
    if (!cursors->is_object()) {
      return common::Result<Hello>::Failure(
          "resume_cursors must be an object");
    }
    for (const auto& [session_id, cursor] : cursors->get_object()) {
      if (session_id.empty()) {
        return common::Result<Hello>::Failure(
            "resume_cursors session id must not be empty");
      }
      if (cursor.is_int64()) {
        if (cursor.get_int64() < 0) {
          return common::Result<Hello>::Failure(
              "resume_cursors values must be >= 0");
        }
        parsed.resume_cursors[std::string(session_id)] = cursor.get_int64();
      } else if (cursor.is_uint64() &&
                 cursor.get_uint64() <=
                     static_cast<std::uint64_t>(
                         std::numeric_limits<std::int64_t>::max())) {
        parsed.resume_cursors[std::string(session_id)] =
            static_cast<std::int64_t>(cursor.get_uint64());
      } else {
        return common::Result<Hello>::Failure(
            "resume_cursors values must be integers");
      }
    }
  }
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

common::Result<TaskClaimRequest> ParseTaskClaim(
    const boost::json::object& message) {
  TaskClaimRequest request;
  if (message.if_contains("task_id") != nullptr) {
    auto task_id = GetPositiveInt64Field(message, "task_id");
    if (!task_id.ok()) {
      return common::Result<TaskClaimRequest>::Failure(task_id.error());
    }
    request.task_id = task_id.value();
  }
  auto session_id = GetOptionalStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<TaskClaimRequest>::Failure(session_id.error());
  }
  request.session_id = std::move(session_id).TakeValue();
  return common::Result<TaskClaimRequest>::Success(std::move(request));
}

common::Result<TaskUpdateRequest> ParseTaskUpdate(
    const boost::json::object& message) {
  TaskUpdateRequest request;
  auto task_id = GetPositiveInt64Field(message, "task_id");
  if (!task_id.ok()) {
    return common::Result<TaskUpdateRequest>::Failure(task_id.error());
  }
  request.task_id = task_id.value();
  auto state = GetStringField(message, "state");
  if (!state.ok()) {
    return common::Result<TaskUpdateRequest>::Failure(state.error());
  }
  if (state.value().empty()) {
    return common::Result<TaskUpdateRequest>::Failure(
        "state must not be empty");
  }
  request.state = std::move(state).TakeValue();
  auto session_id = GetOptionalStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<TaskUpdateRequest>::Failure(session_id.error());
  }
  request.session_id = std::move(session_id).TakeValue();
  return common::Result<TaskUpdateRequest>::Success(std::move(request));
}

common::Result<LeaseAcquireRequest> ParseLeaseAcquire(
    const boost::json::object& message) {
  LeaseAcquireRequest request;
  auto repo = GetStringField(message, "repo");
  if (!repo.ok()) {
    return common::Result<LeaseAcquireRequest>::Failure(repo.error());
  }
  if (repo.value().empty()) {
    return common::Result<LeaseAcquireRequest>::Failure(
        "repo must not be empty");
  }
  request.repo = std::move(repo).TakeValue();
  auto path_glob = GetStringField(message, "path_glob");
  if (!path_glob.ok()) {
    return common::Result<LeaseAcquireRequest>::Failure(path_glob.error());
  }
  if (path_glob.value().empty()) {
    return common::Result<LeaseAcquireRequest>::Failure(
        "path_glob must not be empty");
  }
  request.path_glob = std::move(path_glob).TakeValue();
  auto task_id = GetPositiveInt64Field(message, "task_id");
  if (!task_id.ok()) {
    return common::Result<LeaseAcquireRequest>::Failure(task_id.error());
  }
  request.task_id = task_id.value();
  auto ttl_ms = GetPositiveInt64Field(message, "ttl_ms");
  if (!ttl_ms.ok()) {
    return common::Result<LeaseAcquireRequest>::Failure(ttl_ms.error());
  }
  request.ttl_ms = ttl_ms.value();
  auto session_id = GetOptionalStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<LeaseAcquireRequest>::Failure(session_id.error());
  }
  request.session_id = std::move(session_id).TakeValue();
  return common::Result<LeaseAcquireRequest>::Success(std::move(request));
}

common::Result<LeaseRenewRequest> ParseLeaseRenew(
    const boost::json::object& message) {
  LeaseRenewRequest request;
  auto lease_id = GetPositiveInt64Field(message, "lease_id");
  if (!lease_id.ok()) {
    return common::Result<LeaseRenewRequest>::Failure(lease_id.error());
  }
  request.lease_id = lease_id.value();
  auto ttl_ms = GetPositiveInt64Field(message, "ttl_ms");
  if (!ttl_ms.ok()) {
    return common::Result<LeaseRenewRequest>::Failure(ttl_ms.error());
  }
  request.ttl_ms = ttl_ms.value();
  return common::Result<LeaseRenewRequest>::Success(std::move(request));
}

common::Result<LeaseReleaseRequest> ParseLeaseRelease(
    const boost::json::object& message) {
  LeaseReleaseRequest request;
  auto lease_id = GetPositiveInt64Field(message, "lease_id");
  if (!lease_id.ok()) {
    return common::Result<LeaseReleaseRequest>::Failure(lease_id.error());
  }
  request.lease_id = lease_id.value();
  return common::Result<LeaseReleaseRequest>::Success(std::move(request));
}

common::Result<GateRequest> ParseGateRequest(
    const boost::json::object& message) {
  GateRequest request;
  auto task_id = GetPositiveInt64Field(message, "task_id");
  if (!task_id.ok()) {
    return common::Result<GateRequest>::Failure(task_id.error());
  }
  request.task_id = task_id.value();
  auto session_id = GetOptionalStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<GateRequest>::Failure(session_id.error());
  }
  request.session_id = std::move(session_id).TakeValue();
  const boost::json::value* operation = message.if_contains("operation");
  if (operation == nullptr) {
    return common::Result<GateRequest>::Failure(
        "missing field: operation");
  }
  if (!operation->is_object()) {
    return common::Result<GateRequest>::Failure(
        "operation must be a JSON object");
  }
  request.operation = *operation;
  auto risk_reason = GetStringField(message, "risk_reason");
  if (!risk_reason.ok()) {
    return common::Result<GateRequest>::Failure(risk_reason.error());
  }
  if (risk_reason.value().empty()) {
    return common::Result<GateRequest>::Failure(
        "risk_reason must not be empty");
  }
  request.risk_reason = std::move(risk_reason).TakeValue();
  return common::Result<GateRequest>::Success(std::move(request));
}

common::Result<AttachSessionRequest> ParseAttachSession(
    const boost::json::object& message) {
  AttachSessionRequest request;
  auto attach_code = GetStringField(message, "attach_code");
  if (!attach_code.ok()) {
    return common::Result<AttachSessionRequest>::Failure(
        attach_code.error());
  }
  if (attach_code.value().empty()) {
    return common::Result<AttachSessionRequest>::Failure(
        "attach_code must not be empty");
  }
  request.attach_code = std::move(attach_code).TakeValue();
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<AttachSessionRequest>::Failure(session_id.error());
  }
  if (session_id.value().empty()) {
    return common::Result<AttachSessionRequest>::Failure(
        "session_id must not be empty");
  }
  request.session_id = std::move(session_id).TakeValue();
  auto runtime = GetOptionalStringField(message, "runtime");
  if (!runtime.ok()) {
    return common::Result<AttachSessionRequest>::Failure(runtime.error());
  }
  request.runtime = std::move(runtime).TakeValue();
  auto label = GetOptionalStringField(message, "label");
  if (!label.ok()) {
    return common::Result<AttachSessionRequest>::Failure(label.error());
  }
  request.label = std::move(label).TakeValue();
  return common::Result<AttachSessionRequest>::Success(std::move(request));
}

common::Result<AgentMessageSendRequest> ParseAgentMessageSend(
    const boost::json::object& message) {
  AgentMessageSendRequest request;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<AgentMessageSendRequest>::Failure(
        session_id.error());
  }
  if (session_id.value().empty()) {
    return common::Result<AgentMessageSendRequest>::Failure(
        "session_id must not be empty");
  }
  request.session_id = std::move(session_id).TakeValue();
  auto target_machine_id = GetStringField(message, "target_machine_id");
  if (!target_machine_id.ok()) {
    return common::Result<AgentMessageSendRequest>::Failure(
        target_machine_id.error());
  }
  if (!common::IsValidMachineId(target_machine_id.value())) {
    return common::Result<AgentMessageSendRequest>::Failure(
        "target_machine_id is invalid");
  }
  request.target_machine_id = std::move(target_machine_id).TakeValue();
  auto target_session_id = GetStringField(message, "target_session_id");
  if (!target_session_id.ok()) {
    return common::Result<AgentMessageSendRequest>::Failure(
        target_session_id.error());
  }
  if (target_session_id.value().empty()) {
    return common::Result<AgentMessageSendRequest>::Failure(
        "target_session_id must not be empty");
  }
  request.target_session_id = std::move(target_session_id).TakeValue();
  auto body = GetStringField(message, "body");
  if (!body.ok()) {
    return common::Result<AgentMessageSendRequest>::Failure(body.error());
  }
  if (body.value().empty()) {
    return common::Result<AgentMessageSendRequest>::Failure(
        "body must not be empty");
  }
  if (body.value().size() > kMaxAgentMessageBodyBytes) {
    return common::Result<AgentMessageSendRequest>::Failure(
        "body exceeds maximum size");
  }
  request.body = std::move(body).TakeValue();
  return common::Result<AgentMessageSendRequest>::Success(
      std::move(request));
}

common::Result<AgentInboxFetchRequest> ParseAgentInboxFetch(
    const boost::json::object& message) {
  AgentInboxFetchRequest request;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<AgentInboxFetchRequest>::Failure(
        session_id.error());
  }
  if (session_id.value().empty()) {
    return common::Result<AgentInboxFetchRequest>::Failure(
        "session_id must not be empty");
  }
  request.session_id = std::move(session_id).TakeValue();
  return common::Result<AgentInboxFetchRequest>::Success(
      std::move(request));
}

common::Result<AgentMessageConsumeRequest> ParseAgentMessageConsume(
    const boost::json::object& message) {
  AgentMessageConsumeRequest request;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<AgentMessageConsumeRequest>::Failure(
        session_id.error());
  }
  if (session_id.value().empty()) {
    return common::Result<AgentMessageConsumeRequest>::Failure(
        "session_id must not be empty");
  }
  request.session_id = std::move(session_id).TakeValue();
  auto message_id = GetPositiveInt64Field(message, "message_id");
  if (!message_id.ok()) {
    return common::Result<AgentMessageConsumeRequest>::Failure(
        message_id.error());
  }
  request.message_id = message_id.value();
  return common::Result<AgentMessageConsumeRequest>::Success(
      std::move(request));
}

common::Result<CheckpointExportRequest> ParseCheckpointExportRequest(
    const boost::json::object& message) {
  CheckpointExportRequest request;
  auto task_id = GetPositiveInt64Field(message, "task_id");
  if (!task_id.ok()) {
    return common::Result<CheckpointExportRequest>::Failure(task_id.error());
  }
  request.task_id = task_id.value();
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<CheckpointExportRequest>::Failure(
        session_id.error());
  }
  if (session_id.value().empty()) {
    return common::Result<CheckpointExportRequest>::Failure(
        "session_id must not be empty");
  }
  request.session_id = std::move(session_id).TakeValue();
  auto system_prompt = GetOptionalStringField(message, "system_prompt");
  if (!system_prompt.ok()) {
    return common::Result<CheckpointExportRequest>::Failure(
        system_prompt.error());
  }
  request.system_prompt = std::move(system_prompt).TakeValue();
  const boost::json::value* events = message.if_contains("events");
  if (events == nullptr || !events->is_array()) {
    return common::Result<CheckpointExportRequest>::Failure(
        "checkpoint export request requires an events array");
  }
  for (const boost::json::value& item : events->get_array()) {
    if (!item.is_object()) {
      return common::Result<CheckpointExportRequest>::Failure(
          "each checkpoint event must be a JSON object");
    }
    const boost::json::object& event_object = item.get_object();
    CheckpointEvent event;
    auto seq = GetPositiveInt64Field(event_object, "seq");
    if (!seq.ok()) {
      return common::Result<CheckpointExportRequest>::Failure(seq.error());
    }
    event.seq = seq.value();
    auto event_type = GetStringField(event_object, "event_type");
    if (!event_type.ok()) {
      return common::Result<CheckpointExportRequest>::Failure(
          event_type.error());
    }
    if (event_type.value().empty()) {
      return common::Result<CheckpointExportRequest>::Failure(
          "event_type must not be empty");
    }
    event.event_type = std::move(event_type).TakeValue();
    const boost::json::value* payload = event_object.if_contains("payload");
    if (payload != nullptr) {
      event.payload = *payload;
    } else {
      event.payload = boost::json::object();
    }
    request.events.push_back(std::move(event));
  }
  return common::Result<CheckpointExportRequest>::Success(
      std::move(request));
}

common::Result<CheckpointImportRequest> ParseCheckpointImportRequest(
    const boost::json::object& message) {
  CheckpointImportRequest request;
  auto checkpoint_id = GetPositiveInt64Field(message, "checkpoint_id");
  if (!checkpoint_id.ok()) {
    return common::Result<CheckpointImportRequest>::Failure(
        checkpoint_id.error());
  }
  request.checkpoint_id = checkpoint_id.value();
  auto task_id = GetPositiveInt64Field(message, "task_id");
  if (!task_id.ok()) {
    return common::Result<CheckpointImportRequest>::Failure(task_id.error());
  }
  request.task_id = task_id.value();
  auto source_machine = GetStringField(message, "source_machine");
  if (!source_machine.ok()) {
    return common::Result<CheckpointImportRequest>::Failure(
        source_machine.error());
  }
  if (source_machine.value().empty()) {
    return common::Result<CheckpointImportRequest>::Failure(
        "source_machine must not be empty");
  }
  request.source_machine = std::move(source_machine).TakeValue();
  auto checkpoint = GetObjectField(message, "checkpoint");
  if (!checkpoint.ok()) {
    return common::Result<CheckpointImportRequest>::Failure(
        checkpoint.error());
  }
  request.checkpoint = std::move(checkpoint).TakeValue();
  return common::Result<CheckpointImportRequest>::Success(
      std::move(request));
}

std::string BuildHello(const Hello& hello) {
  boost::json::object object;
  object["type"] = message_type::kHello;
  object["protocol_version"] = hello.protocol_version;
  object["machine_id"] = hello.machine_id;
  object["hostname"] = hello.hostname;
  object["os"] = hello.os;
  object["arch"] = hello.arch;
  object["worker_version"] = hello.worker_version;
  boost::json::array capabilities;
  for (const std::string& capability : hello.capabilities) {
    capabilities.push_back(boost::json::value(std::string_view(capability)));
  }
  object["capabilities"] = std::move(capabilities);
  boost::json::object resume_cursors;
  for (const auto& [session_id, cursor] : hello.resume_cursors) {
    resume_cursors[session_id] = cursor;
  }
  object["resume_cursors"] = std::move(resume_cursors);
  return SerializeJson(object);
}

std::string BuildHeartbeat() {
  boost::json::object object;
  object["type"] = message_type::kHeartbeat;
  return SerializeJson(object);
}

std::string BuildEvents(const std::vector<IncomingEvent>& events,
                        std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kEvents;
  boost::json::array array;
  for (const IncomingEvent& event : events) {
    boost::json::object item;
    item["session_id"] = event.session_id;
    item["seq"] = event.seq;
    item["event_type"] = event.event_type;
    item["payload"] = event.payload;
    array.push_back(std::move(item));
  }
  object["events"] = std::move(array);
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildTaskClaim(const TaskClaimRequest& request,
                           std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kTaskClaim;
  if (request.task_id > 0) {
    object["task_id"] = request.task_id;
  }
  if (!request.session_id.empty()) {
    object["session_id"] = request.session_id;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildTaskUpdate(const TaskUpdateRequest& request,
                            std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kTaskUpdate;
  object["task_id"] = request.task_id;
  object["state"] = request.state;
  if (!request.session_id.empty()) {
    object["session_id"] = request.session_id;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildLeaseAcquire(const LeaseAcquireRequest& request,
                              std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kLeaseAcquire;
  object["repo"] = request.repo;
  object["path_glob"] = request.path_glob;
  object["task_id"] = request.task_id;
  object["ttl_ms"] = request.ttl_ms;
  if (!request.session_id.empty()) {
    object["session_id"] = request.session_id;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildLeaseRenew(const LeaseRenewRequest& request,
                            std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kLeaseRenew;
  object["lease_id"] = request.lease_id;
  object["ttl_ms"] = request.ttl_ms;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildLeaseRelease(const LeaseReleaseRequest& request,
                              std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kLeaseRelease;
  object["lease_id"] = request.lease_id;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildGateRequestFrame(const GateRequest& request,
                                  std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kGateRequest;
  object["task_id"] = request.task_id;
  if (!request.session_id.empty()) {
    object["session_id"] = request.session_id;
  }
  object["operation"] = request.operation;
  object["risk_reason"] = request.risk_reason;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildAttachSession(const AttachSessionRequest& request,
                               std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kAttachSession;
  object["attach_code"] = request.attach_code;
  object["session_id"] = request.session_id;
  if (!request.runtime.empty()) {
    object["runtime"] = request.runtime;
  }
  if (!request.label.empty()) {
    object["label"] = request.label;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

namespace {
std::string BuildCheckpointErrorFrame(std::string_view type,
                                      std::string_view code,
                                      std::string_view message,
                                      std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = type;
  object["ok"] = false;
  object["code"] = code;
  object["message"] = message;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}
}  // namespace

std::string BuildCheckpointExported(const boost::json::object& checkpoint,
                                    std::string_view dropped_fields_note,
                                    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kCheckpointExported;
  object["ok"] = true;
  object["checkpoint"] = checkpoint;
  object["dropped_fields_note"] = dropped_fields_note;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildCheckpointExportedError(
    std::string_view code, std::string_view message,
    std::string_view correlation_id) {
  return BuildCheckpointErrorFrame(message_type::kCheckpointExported, code,
                                   message, correlation_id);
}

std::string BuildCheckpointImported(std::string_view session_id,
                                    std::string_view dropped_fields_note,
                                    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kCheckpointImported;
  object["ok"] = true;
  object["session_id"] = session_id;
  object["dropped_fields_note"] = dropped_fields_note;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildCheckpointImportedError(
    std::string_view code, std::string_view message,
    std::string_view correlation_id) {
  return BuildCheckpointErrorFrame(message_type::kCheckpointImported, code,
                                   message, correlation_id);
}

std::string BuildAgentMessageSend(const AgentMessageSendRequest& request,
                                  std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kAgentMessageSend;
  object["session_id"] = request.session_id;
  object["target_machine_id"] = request.target_machine_id;
  object["target_session_id"] = request.target_session_id;
  object["body"] = request.body;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildAgentInboxFetch(const AgentInboxFetchRequest& request,
                                 std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kAgentInboxFetch;
  object["session_id"] = request.session_id;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildAgentMessageConsume(
    const AgentMessageConsumeRequest& request,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kAgentMessageConsume;
  object["session_id"] = request.session_id;
  object["message_id"] = request.message_id;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<Welcome> ParseWelcome(const boost::json::object& message) {
  auto version = GetInt64Field(message, "protocol_version");
  if (!version.ok()) {
    return common::Result<Welcome>::Failure(version.error());
  }
  if (version.value() < 0 || version.value() > 1000000) {
    return common::Result<Welcome>::Failure(
        "welcome protocol_version out of range");
  }
  auto machine_id = GetStringField(message, "machine_id");
  if (!machine_id.ok()) {
    return common::Result<Welcome>::Failure(machine_id.error());
  }
  if (machine_id.value().empty()) {
    return common::Result<Welcome>::Failure(
        "welcome machine_id must not be empty");
  }
  Welcome welcome;
  welcome.protocol_version = static_cast<int>(version.value());
  welcome.machine_id = std::move(machine_id).TakeValue();
  return common::Result<Welcome>::Success(std::move(welcome));
}

common::Result<CursorAck> ParseCursorAck(const boost::json::object& message) {
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<CursorAck>::Failure(session_id.error());
  }
  if (session_id.value().empty()) {
    return common::Result<CursorAck>::Failure(
        "cursor_ack session_id must not be empty");
  }
  auto acked_seq = GetInt64Field(message, "acked_seq");
  if (!acked_seq.ok()) {
    return common::Result<CursorAck>::Failure(acked_seq.error());
  }
  if (acked_seq.value() < 0) {
    return common::Result<CursorAck>::Failure(
        "cursor_ack acked_seq must be >= 0");
  }
  CursorAck ack;
  ack.session_id = std::move(session_id).TakeValue();
  ack.acked_seq = acked_seq.value();
  return common::Result<CursorAck>::Success(std::move(ack));
}

common::Result<ErrorFrame> ParseError(const boost::json::object& message) {
  auto code = GetStringField(message, "code");
  if (!code.ok()) {
    return common::Result<ErrorFrame>::Failure(code.error());
  }
  if (code.value().empty()) {
    return common::Result<ErrorFrame>::Failure(
        "error code must not be empty");
  }
  auto text = GetOptionalStringField(message, "message");
  if (!text.ok()) {
    return common::Result<ErrorFrame>::Failure(text.error());
  }
  ErrorFrame frame;
  frame.code = std::move(code).TakeValue();
  frame.message = std::move(text).TakeValue();
  return common::Result<ErrorFrame>::Success(std::move(frame));
}

common::Result<TaskInfo> ParseTaskInfo(const boost::json::object& object) {
  TaskInfo task;
  auto id = GetPositiveInt64Field(object, "id");
  if (!id.ok()) {
    return common::Result<TaskInfo>::Failure(id.error());
  }
  task.id = id.value();
  auto title = GetStringField(object, "title");
  if (!title.ok()) {
    return common::Result<TaskInfo>::Failure(title.error());
  }
  task.title = std::move(title).TakeValue();
  auto goal = GetStringField(object, "goal");
  if (!goal.ok()) {
    return common::Result<TaskInfo>::Failure(goal.error());
  }
  task.goal = std::move(goal).TakeValue();
  auto repo = GetStringField(object, "repo");
  if (!repo.ok()) {
    return common::Result<TaskInfo>::Failure(repo.error());
  }
  task.repo = std::move(repo).TakeValue();
  auto base_ref = GetStringField(object, "base_ref");
  if (!base_ref.ok()) {
    return common::Result<TaskInfo>::Failure(base_ref.error());
  }
  task.base_ref = std::move(base_ref).TakeValue();
  auto branch = GetStringField(object, "branch");
  if (!branch.ok()) {
    return common::Result<TaskInfo>::Failure(branch.error());
  }
  task.branch = std::move(branch).TakeValue();
  auto required_capabilities =
      GetStringArrayField(object, "required_capabilities");
  if (!required_capabilities.ok()) {
    return common::Result<TaskInfo>::Failure(required_capabilities.error());
  }
  task.required_capabilities = std::move(required_capabilities).TakeValue();
  auto path_scope = GetStringArrayField(object, "path_scope");
  if (!path_scope.ok()) {
    return common::Result<TaskInfo>::Failure(path_scope.error());
  }
  task.path_scope = std::move(path_scope).TakeValue();
  auto execution_mode = GetOptionalStringField(object, "execution_mode");
  if (!execution_mode.ok()) {
    return common::Result<TaskInfo>::Failure(execution_mode.error());
  }
  task.execution_mode = execution_mode.value().empty()
                            ? std::string(kExecutionModeLaunch)
                            : std::move(execution_mode).TakeValue();
  if (task.execution_mode != kExecutionModeLaunch &&
      task.execution_mode != kExecutionModeAttach) {
    return common::Result<TaskInfo>::Failure(
        "execution_mode must be launch or attach");
  }
  auto state = GetStringField(object, "state");
  if (!state.ok()) {
    return common::Result<TaskInfo>::Failure(state.error());
  }
  task.state = std::move(state).TakeValue();
  auto owner_machine = GetStringField(object, "owner_machine");
  if (!owner_machine.ok()) {
    return common::Result<TaskInfo>::Failure(owner_machine.error());
  }
  task.owner_machine = std::move(owner_machine).TakeValue();
  auto owner_session = GetStringField(object, "owner_session");
  if (!owner_session.ok()) {
    return common::Result<TaskInfo>::Failure(owner_session.error());
  }
  task.owner_session = std::move(owner_session).TakeValue();
  auto created_at_ms = GetInt64Field(object, "created_at_ms");
  if (!created_at_ms.ok()) {
    return common::Result<TaskInfo>::Failure(created_at_ms.error());
  }
  task.created_at_ms = created_at_ms.value();
  auto updated_at_ms = GetInt64Field(object, "updated_at_ms");
  if (!updated_at_ms.ok()) {
    return common::Result<TaskInfo>::Failure(updated_at_ms.error());
  }
  task.updated_at_ms = updated_at_ms.value();
  return common::Result<TaskInfo>::Success(std::move(task));
}

common::Result<LeaseInfo> ParseLeaseInfo(const boost::json::object& object) {
  LeaseInfo lease;
  auto id = GetPositiveInt64Field(object, "id");
  if (!id.ok()) {
    return common::Result<LeaseInfo>::Failure(id.error());
  }
  lease.id = id.value();
  auto repo = GetStringField(object, "repo");
  if (!repo.ok()) {
    return common::Result<LeaseInfo>::Failure(repo.error());
  }
  lease.repo = std::move(repo).TakeValue();
  auto path_glob = GetStringField(object, "path_glob");
  if (!path_glob.ok()) {
    return common::Result<LeaseInfo>::Failure(path_glob.error());
  }
  lease.path_glob = std::move(path_glob).TakeValue();
  auto holder_machine = GetStringField(object, "holder_machine");
  if (!holder_machine.ok()) {
    return common::Result<LeaseInfo>::Failure(holder_machine.error());
  }
  lease.holder_machine = std::move(holder_machine).TakeValue();
  auto holder_session = GetStringField(object, "holder_session");
  if (!holder_session.ok()) {
    return common::Result<LeaseInfo>::Failure(holder_session.error());
  }
  lease.holder_session = std::move(holder_session).TakeValue();
  auto task_id = GetPositiveInt64Field(object, "task_id");
  if (!task_id.ok()) {
    return common::Result<LeaseInfo>::Failure(task_id.error());
  }
  lease.task_id = task_id.value();
  auto granted_at_ms = GetInt64Field(object, "granted_at_ms");
  if (!granted_at_ms.ok()) {
    return common::Result<LeaseInfo>::Failure(granted_at_ms.error());
  }
  lease.granted_at_ms = granted_at_ms.value();
  auto expires_at_ms = GetInt64Field(object, "expires_at_ms");
  if (!expires_at_ms.ok()) {
    return common::Result<LeaseInfo>::Failure(expires_at_ms.error());
  }
  lease.expires_at_ms = expires_at_ms.value();
  auto state = GetStringField(object, "state");
  if (!state.ok()) {
    return common::Result<LeaseInfo>::Failure(state.error());
  }
  lease.state = std::move(state).TakeValue();
  return common::Result<LeaseInfo>::Success(std::move(lease));
}

common::Result<GateInfo> ParseGateInfo(const boost::json::object& object) {
  GateInfo gate;
  auto id = GetPositiveInt64Field(object, "id");
  if (!id.ok()) {
    return common::Result<GateInfo>::Failure(id.error());
  }
  gate.id = id.value();
  auto task_id = GetPositiveInt64Field(object, "task_id");
  if (!task_id.ok()) {
    return common::Result<GateInfo>::Failure(task_id.error());
  }
  gate.task_id = task_id.value();
  auto machine_id = GetStringField(object, "machine_id");
  if (!machine_id.ok()) {
    return common::Result<GateInfo>::Failure(machine_id.error());
  }
  gate.machine_id = std::move(machine_id).TakeValue();
  auto session_id = GetStringField(object, "session_id");
  if (!session_id.ok()) {
    return common::Result<GateInfo>::Failure(session_id.error());
  }
  gate.session_id = std::move(session_id).TakeValue();
  auto operation = GetObjectField(object, "operation");
  if (!operation.ok()) {
    return common::Result<GateInfo>::Failure(operation.error());
  }
  gate.operation = std::move(operation).TakeValue();
  auto risk_reason = GetStringField(object, "risk_reason");
  if (!risk_reason.ok()) {
    return common::Result<GateInfo>::Failure(risk_reason.error());
  }
  gate.risk_reason = std::move(risk_reason).TakeValue();
  auto state = GetStringField(object, "state");
  if (!state.ok()) {
    return common::Result<GateInfo>::Failure(state.error());
  }
  gate.state = std::move(state).TakeValue();
  auto decided_by = GetStringField(object, "decided_by");
  if (!decided_by.ok()) {
    return common::Result<GateInfo>::Failure(decided_by.error());
  }
  gate.decided_by = std::move(decided_by).TakeValue();
  const boost::json::value* decided_at = object.if_contains("decided_at_ms");
  if (decided_at != nullptr && !decided_at->is_null()) {
    if (!decided_at->is_int64() &&
        !(decided_at->is_uint64() &&
          decided_at->get_uint64() <=
              static_cast<std::uint64_t>(
                  std::numeric_limits<std::int64_t>::max()))) {
      return common::Result<GateInfo>::Failure(
          "field is not an integer: decided_at_ms");
    }
    gate.decided_at_ms = decided_at->is_int64()
                             ? decided_at->get_int64()
                             : static_cast<std::int64_t>(
                                   decided_at->get_uint64());
  }
  auto created_at_ms = GetInt64Field(object, "created_at_ms");
  if (!created_at_ms.ok()) {
    return common::Result<GateInfo>::Failure(created_at_ms.error());
  }
  gate.created_at_ms = created_at_ms.value();
  return common::Result<GateInfo>::Success(std::move(gate));
}

common::Result<TaskInfo> ParseTaskClaimed(
    const boost::json::object& message) {
  auto task = GetObjectField(message, "task");
  if (!task.ok()) {
    return common::Result<TaskInfo>::Failure(task.error());
  }
  return ParseTaskInfo(task.value());
}

common::Result<TaskInfo> ParseTaskUpdated(
    const boost::json::object& message) {
  auto task = GetObjectField(message, "task");
  if (!task.ok()) {
    return common::Result<TaskInfo>::Failure(task.error());
  }
  return ParseTaskInfo(task.value());
}

common::Result<LeaseInfo> ParseLeaseGranted(
    const boost::json::object& message) {
  auto lease = GetObjectField(message, "lease");
  if (!lease.ok()) {
    return common::Result<LeaseInfo>::Failure(lease.error());
  }
  return ParseLeaseInfo(lease.value());
}

common::Result<LeaseInfo> ParseLeaseRenewed(
    const boost::json::object& message) {
  auto lease = GetObjectField(message, "lease");
  if (!lease.ok()) {
    return common::Result<LeaseInfo>::Failure(lease.error());
  }
  return ParseLeaseInfo(lease.value());
}

common::Result<LeaseInfo> ParseLeaseReleased(
    const boost::json::object& message) {
  auto lease = GetObjectField(message, "lease");
  if (!lease.ok()) {
    return common::Result<LeaseInfo>::Failure(lease.error());
  }
  return ParseLeaseInfo(lease.value());
}

common::Result<LeaseInfo> ParseLeaseRevoked(
    const boost::json::object& message) {
  auto lease = GetObjectField(message, "lease");
  if (!lease.ok()) {
    return common::Result<LeaseInfo>::Failure(lease.error());
  }
  return ParseLeaseInfo(lease.value());
}

common::Result<GateInfo> ParseGatePending(
    const boost::json::object& message) {
  auto gate = GetObjectField(message, "gate");
  if (!gate.ok()) {
    return common::Result<GateInfo>::Failure(gate.error());
  }
  return ParseGateInfo(gate.value());
}

common::Result<GateInfo> ParseGateDecision(
    const boost::json::object& message) {
  auto gate = GetObjectField(message, "gate");
  if (!gate.ok()) {
    return common::Result<GateInfo>::Failure(gate.error());
  }
  return ParseGateInfo(gate.value());
}

namespace {

common::Result<AgentMessage> ParseAgentMessageRecord(
    const boost::json::object& object) {
  AgentMessage parsed;
  auto id = GetPositiveInt64Field(object, "id");
  if (!id.ok()) {
    return common::Result<AgentMessage>::Failure(id.error());
  }
  parsed.id = id.value();
  auto from_machine_id = GetStringField(object, "from_machine_id");
  if (!from_machine_id.ok()) {
    return common::Result<AgentMessage>::Failure(from_machine_id.error());
  }
  if (from_machine_id.value().empty()) {
    return common::Result<AgentMessage>::Failure(
        "from_machine_id must not be empty");
  }
  parsed.from_machine_id = std::move(from_machine_id).TakeValue();
  auto from_session_id = GetStringField(object, "from_session_id");
  if (!from_session_id.ok()) {
    return common::Result<AgentMessage>::Failure(from_session_id.error());
  }
  if (from_session_id.value().empty()) {
    return common::Result<AgentMessage>::Failure(
        "from_session_id must not be empty");
  }
  parsed.from_session_id = std::move(from_session_id).TakeValue();
  auto to_machine_id = GetStringField(object, "to_machine_id");
  if (!to_machine_id.ok()) {
    return common::Result<AgentMessage>::Failure(to_machine_id.error());
  }
  if (to_machine_id.value().empty()) {
    return common::Result<AgentMessage>::Failure(
        "to_machine_id must not be empty");
  }
  parsed.to_machine_id = std::move(to_machine_id).TakeValue();
  auto to_session_id = GetStringField(object, "to_session_id");
  if (!to_session_id.ok()) {
    return common::Result<AgentMessage>::Failure(to_session_id.error());
  }
  if (to_session_id.value().empty()) {
    return common::Result<AgentMessage>::Failure(
        "to_session_id must not be empty");
  }
  parsed.to_session_id = std::move(to_session_id).TakeValue();
  auto body = GetStringField(object, "body");
  if (!body.ok()) {
    return common::Result<AgentMessage>::Failure(body.error());
  }
  if (body.value().empty()) {
    return common::Result<AgentMessage>::Failure("body must not be empty");
  }
  if (body.value().size() > kMaxAgentMessageBodyBytes) {
    return common::Result<AgentMessage>::Failure(
        "body exceeds maximum size");
  }
  parsed.body = std::move(body).TakeValue();
  auto state = GetStringField(object, "state");
  if (!state.ok()) {
    return common::Result<AgentMessage>::Failure(state.error());
  }
  if (state.value() != "queued" && state.value() != "delivered" &&
      state.value() != "consumed") {
    return common::Result<AgentMessage>::Failure(
        "invalid agent message state");
  }
  parsed.state = std::move(state).TakeValue();
  auto created_at_ms = GetInt64Field(object, "created_at_ms");
  if (!created_at_ms.ok()) {
    return common::Result<AgentMessage>::Failure(created_at_ms.error());
  }
  if (created_at_ms.value() < 0) {
    return common::Result<AgentMessage>::Failure(
        "created_at_ms must not be negative");
  }
  parsed.created_at_ms = created_at_ms.value();
  const boost::json::value* delivered_at_ms =
      object.if_contains("delivered_at_ms");
  if (delivered_at_ms != nullptr && !delivered_at_ms->is_null()) {
    auto delivered = GetInt64Field(object, "delivered_at_ms");
    if (!delivered.ok()) {
      return common::Result<AgentMessage>::Failure(delivered.error());
    }
    if (delivered.value() < 0) {
      return common::Result<AgentMessage>::Failure(
          "delivered_at_ms must not be negative");
    }
    parsed.delivered_at_ms = delivered.value();
  }
  const boost::json::value* consumed_at_ms =
      object.if_contains("consumed_at_ms");
  if (consumed_at_ms != nullptr && !consumed_at_ms->is_null()) {
    auto consumed = GetInt64Field(object, "consumed_at_ms");
    if (!consumed.ok()) {
      return common::Result<AgentMessage>::Failure(consumed.error());
    }
    if (consumed.value() < 0) {
      return common::Result<AgentMessage>::Failure(
          "consumed_at_ms must not be negative");
    }
    parsed.consumed_at_ms = consumed.value();
  }
  return common::Result<AgentMessage>::Success(std::move(parsed));
}

}  // namespace

common::Result<AgentMessage> ParseAgentMessageFrame(
    const boost::json::object& message) {
  auto object = GetObjectField(message, "message");
  if (!object.ok()) {
    return common::Result<AgentMessage>::Failure(object.error());
  }
  return ParseAgentMessageRecord(object.value());
}

boost::json::object AgentMessageToJson(const AgentMessage& message) {
  boost::json::object object;
  object["id"] = message.id;
  object["from_machine_id"] = message.from_machine_id;
  object["from_session_id"] = message.from_session_id;
  object["to_machine_id"] = message.to_machine_id;
  object["to_session_id"] = message.to_session_id;
  object["body"] = message.body;
  object["state"] = message.state;
  object["created_at_ms"] = message.created_at_ms;
  if (message.delivered_at_ms.has_value()) {
    object["delivered_at_ms"] = message.delivered_at_ms.value();
  } else {
    object["delivered_at_ms"] = nullptr;
  }
  if (message.consumed_at_ms.has_value()) {
    object["consumed_at_ms"] = message.consumed_at_ms.value();
  } else {
    object["consumed_at_ms"] = nullptr;
  }
  return object;
}

common::Result<AgentInbox> ParseAgentInbox(
    const boost::json::object& message) {
  AgentInbox inbox;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<AgentInbox>::Failure(session_id.error());
  }
  if (session_id.value().empty()) {
    return common::Result<AgentInbox>::Failure(
        "session_id must not be empty");
  }
  inbox.session_id = std::move(session_id).TakeValue();
  const boost::json::value* messages = message.if_contains("messages");
  if (messages == nullptr || !messages->is_array()) {
    return common::Result<AgentInbox>::Failure(
        "agent inbox requires a messages array");
  }
  for (const boost::json::value& item : messages->get_array()) {
    if (!item.is_object()) {
      return common::Result<AgentInbox>::Failure(
          "each agent inbox message must be a JSON object");
    }
    auto parsed = ParseAgentMessageRecord(item.get_object());
    if (!parsed.ok()) {
      return common::Result<AgentInbox>::Failure(parsed.error());
    }
    inbox.messages.push_back(std::move(parsed).TakeValue());
  }
  return common::Result<AgentInbox>::Success(std::move(inbox));
}

common::Result<AttachSessionResult> ParseSessionAttached(
    const boost::json::object& message) {
  AttachSessionResult result;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<AttachSessionResult>::Failure(session_id.error());
  }
  if (session_id.value().empty()) {
    return common::Result<AttachSessionResult>::Failure(
        "session_id must not be empty");
  }
  result.session_id = std::move(session_id).TakeValue();
  auto task = GetObjectField(message, "task");
  if (!task.ok()) {
    return common::Result<AttachSessionResult>::Failure(task.error());
  }
  auto parsed_task = ParseTaskInfo(task.value());
  if (!parsed_task.ok()) {
    return common::Result<AttachSessionResult>::Failure(parsed_task.error());
  }
  result.task = std::move(parsed_task).TakeValue();
  return common::Result<AttachSessionResult>::Success(std::move(result));
}

namespace {
struct CheckpointStatusFields {
  bool ok = false;
  std::string code;
  std::string message;
};

common::Result<CheckpointStatusFields> ParseCheckpointStatusFields(
    const boost::json::object& message) {
  auto ok = GetBoolField(message, "ok");
  if (!ok.ok()) {
    return common::Result<CheckpointStatusFields>::Failure(ok.error());
  }
  if (ok.value()) {
    return common::Result<CheckpointStatusFields>::Success({true, {}, {}});
  }
  auto code = GetStringField(message, "code");
  if (!code.ok()) {
    return common::Result<CheckpointStatusFields>::Failure(code.error());
  }
  auto error_message = GetStringField(message, "message");
  if (!error_message.ok()) {
    return common::Result<CheckpointStatusFields>::Failure(
        error_message.error());
  }
  return common::Result<CheckpointStatusFields>::Success(
      {false, std::move(code).TakeValue(),
       std::move(error_message).TakeValue()});
}
}  // namespace

common::Result<CheckpointExportResult> ParseCheckpointExported(
    const boost::json::object& message) {
  CheckpointExportResult result;
  auto status = ParseCheckpointStatusFields(message);
  if (!status.ok()) {
    return common::Result<CheckpointExportResult>::Failure(status.error());
  }
  result.ok = status.value().ok;
  if (!result.ok) {
    result.code = status.value().code;
    result.message = status.value().message;
    return common::Result<CheckpointExportResult>::Success(
        std::move(result));
  }
  auto checkpoint = GetObjectField(message, "checkpoint");
  if (!checkpoint.ok()) {
    return common::Result<CheckpointExportResult>::Failure(
        checkpoint.error());
  }
  result.checkpoint = std::move(checkpoint).TakeValue();
  auto note = GetStringField(message, "dropped_fields_note");
  if (!note.ok()) {
    return common::Result<CheckpointExportResult>::Failure(note.error());
  }
  result.dropped_fields_note = std::move(note).TakeValue();
  return common::Result<CheckpointExportResult>::Success(
      std::move(result));
}

common::Result<CheckpointImportResult> ParseCheckpointImported(
    const boost::json::object& message) {
  CheckpointImportResult result;
  auto status = ParseCheckpointStatusFields(message);
  if (!status.ok()) {
    return common::Result<CheckpointImportResult>::Failure(status.error());
  }
  result.ok = status.value().ok;
  if (!result.ok) {
    result.code = status.value().code;
    result.message = status.value().message;
    return common::Result<CheckpointImportResult>::Success(
        std::move(result));
  }
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<CheckpointImportResult>::Failure(
        session_id.error());
  }
  if (session_id.value().empty()) {
    return common::Result<CheckpointImportResult>::Failure(
        "session_id must not be empty");
  }
  result.session_id = std::move(session_id).TakeValue();
  auto note = GetStringField(message, "dropped_fields_note");
  if (!note.ok()) {
    return common::Result<CheckpointImportResult>::Failure(note.error());
  }
  result.dropped_fields_note = std::move(note).TakeValue();
  return common::Result<CheckpointImportResult>::Success(
      std::move(result));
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

std::string BuildTaskClaimed(const boost::json::object& task,
                             std::string_view correlation_id) {
  return BuildRecordFrame(message_type::kTaskClaimed, "task", task,
                          correlation_id);
}

std::string BuildTaskUpdated(const boost::json::object& task,
                             std::string_view correlation_id) {
  return BuildRecordFrame(message_type::kTaskUpdated, "task", task,
                          correlation_id);
}

std::string BuildLeaseGranted(const boost::json::object& lease,
                              std::string_view correlation_id) {
  return BuildRecordFrame(message_type::kLeaseGranted, "lease", lease,
                          correlation_id);
}

std::string BuildLeaseRenewed(const boost::json::object& lease,
                              std::string_view correlation_id) {
  return BuildRecordFrame(message_type::kLeaseRenewed, "lease", lease,
                          correlation_id);
}

std::string BuildLeaseReleased(const boost::json::object& lease,
                               std::string_view correlation_id) {
  return BuildRecordFrame(message_type::kLeaseReleased, "lease", lease,
                          correlation_id);
}

std::string BuildLeaseRevoked(const boost::json::object& lease) {
  return BuildRecordFrame(message_type::kLeaseRevoked, "lease", lease, {});
}

std::string BuildGatePending(const boost::json::object& gate,
                             std::string_view correlation_id) {
  return BuildRecordFrame(message_type::kGatePending, "gate", gate,
                          correlation_id);
}

std::string BuildGateDecision(const boost::json::object& gate) {
  return BuildRecordFrame(message_type::kGateDecision, "gate", gate, {});
}

std::string BuildSessionAttached(const boost::json::object& task,
                                 std::string_view session_id,
                                 std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kSessionAttached;
  object["task"] = task;
  object["session_id"] = session_id;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildCheckpointExportRequest(
    const CheckpointExportRequest& request,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kCheckpointExportRequest;
  object["task_id"] = request.task_id;
  object["session_id"] = request.session_id;
  if (!request.system_prompt.empty()) {
    object["system_prompt"] = request.system_prompt;
  }
  boost::json::array events;
  for (const CheckpointEvent& event : request.events) {
    boost::json::object item;
    item["seq"] = event.seq;
    item["event_type"] = event.event_type;
    item["payload"] = event.payload;
    events.push_back(std::move(item));
  }
  object["events"] = std::move(events);
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildCheckpointImportRequest(
    const CheckpointImportRequest& request,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kCheckpointImportRequest;
  object["checkpoint_id"] = request.checkpoint_id;
  object["task_id"] = request.task_id;
  object["source_machine"] = request.source_machine;
  object["checkpoint"] = request.checkpoint;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

std::string BuildAgentMessageSent(const boost::json::object& message,
                                  std::string_view correlation_id) {
  return BuildRecordFrame(message_type::kAgentMessageSent, "message", message,
                          correlation_id);
}

std::string BuildAgentMessageConsumed(const boost::json::object& message,
                                      std::string_view correlation_id) {
  return BuildRecordFrame(message_type::kAgentMessageConsumed, "message",
                          message, correlation_id);
}

std::string BuildAgentMessage(const boost::json::object& message) {
  return BuildRecordFrame(message_type::kAgentMessage, "message", message,
                          {});
}

std::string BuildAgentInbox(const AgentInbox& inbox,
                            std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kAgentInbox;
  object["session_id"] = inbox.session_id;
  boost::json::array messages;
  for (const AgentMessage& message : inbox.messages) {
    messages.push_back(boost::json::value(AgentMessageToJson(message)));
  }
  object["messages"] = std::move(messages);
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

std::string BuildTaskNotification(std::int64_t task_id) {
  return BuildIdNotification(message_type::kTask, "task_id", task_id);
}

std::string BuildLeaseNotification(std::int64_t lease_id) {
  return BuildIdNotification(message_type::kLease, "lease_id", lease_id);
}

std::string BuildGateNotification(std::int64_t gate_id) {
  return BuildIdNotification(message_type::kGate, "gate_id", gate_id);
}

std::string BuildCheckpointNotification(std::int64_t checkpoint_id) {
  return BuildIdNotification(message_type::kCheckpoint, "checkpoint_id",
                             checkpoint_id);
}

std::string BuildAlertNotification(std::int64_t alert_id) {
  return BuildIdNotification(message_type::kAlert, "alert_id", alert_id);
}

std::string BuildAgentMessageNotification(std::int64_t message_id) {
  return BuildIdNotification(message_type::kAgentMessageNotification,
                             "message_id", message_id);
}

}  // namespace agent_hub::protocol
