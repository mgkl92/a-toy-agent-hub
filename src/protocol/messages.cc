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
#include "protocol/capabilities.h"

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

namespace {

bool IsValidResourceName(std::string_view value) {
  if (value.empty() || value.front() == '.') {
    return false;
  }
  for (const char c : value) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (!((byte >= 'a' && byte <= 'z') ||
          (byte >= 'A' && byte <= 'Z') ||
          (byte >= '0' && byte <= '9') || c == '.' || c == '_' ||
          c == '-')) {
      return false;
    }
  }
  return true;
}

common::Result<std::map<std::string, std::int64_t>> ParseCursorMap(
    const boost::json::object& message, std::string_view key) {
  std::map<std::string, std::int64_t> cursors;
  const boost::json::value* field = message.if_contains(key);
  if (field == nullptr) {
    return common::Result<std::map<std::string, std::int64_t>>::Success(
        std::move(cursors));
  }
  if (!field->is_object()) {
    return common::Result<std::map<std::string, std::int64_t>>::Failure(
        std::string(key) + " must be an object");
  }
  for (const auto& [session_id, cursor] : field->get_object()) {
    if (session_id.empty()) {
      return common::Result<std::map<std::string, std::int64_t>>::Failure(
          std::string(key) + " session id must not be empty");
    }
    if (cursor.is_int64()) {
      if (cursor.get_int64() < 0) {
        return common::Result<std::map<std::string, std::int64_t>>::Failure(
            std::string(key) + " values must be >= 0");
      }
      cursors[std::string(session_id)] = cursor.get_int64();
    } else if (cursor.is_uint64() &&
               cursor.get_uint64() <=
                   static_cast<std::uint64_t>(
                       std::numeric_limits<std::int64_t>::max())) {
      cursors[std::string(session_id)] =
          static_cast<std::int64_t>(cursor.get_uint64());
    } else {
      return common::Result<std::map<std::string, std::int64_t>>::Failure(
          std::string(key) + " values must be integers");
    }
  }
  return common::Result<std::map<std::string, std::int64_t>>::Success(
      std::move(cursors));
}

common::Result<std::vector<RepositoryDescriptor>> ParseRepositories(
    const boost::json::object& message) {
  std::vector<RepositoryDescriptor> repositories;
  const boost::json::value* field = message.if_contains("repositories");
  if (field == nullptr) {
    return common::Result<std::vector<RepositoryDescriptor>>::Success(
        std::move(repositories));
  }
  if (!field->is_array()) {
    return common::Result<std::vector<RepositoryDescriptor>>::Failure(
        "repositories must be an array");
  }
  for (const boost::json::value& item : field->get_array()) {
    if (!item.is_object()) {
      return common::Result<std::vector<RepositoryDescriptor>>::Failure(
          "repositories entries must be objects");
    }
    const boost::json::object& object = item.as_object();
    auto name = GetStringField(object, "name");
    if (!name.ok() || !IsValidResourceName(name.value())) {
      return common::Result<std::vector<RepositoryDescriptor>>::Failure(
          "repository name is invalid");
    }
    auto base_ref = GetOptionalStringField(object, "default_base_ref");
    if (!base_ref.ok()) {
      return common::Result<std::vector<RepositoryDescriptor>>::Failure(
          base_ref.error());
    }
    if (base_ref.value().size() > 256) {
      return common::Result<std::vector<RepositoryDescriptor>>::Failure(
          "default_base_ref is too long");
    }
    RepositoryDescriptor descriptor;
    descriptor.name = std::move(name).TakeValue();
    descriptor.default_base_ref = std::move(base_ref).TakeValue();
    repositories.push_back(std::move(descriptor));
  }
  return common::Result<std::vector<RepositoryDescriptor>>::Success(
      std::move(repositories));
}

common::Result<std::vector<RuntimeDescriptor>> ParseRuntimes(
    const boost::json::object& message) {
  std::vector<RuntimeDescriptor> runtimes;
  const boost::json::value* field = message.if_contains("runtimes");
  if (field == nullptr) {
    return common::Result<std::vector<RuntimeDescriptor>>::Success(
        std::move(runtimes));
  }
  if (!field->is_array()) {
    return common::Result<std::vector<RuntimeDescriptor>>::Failure(
        "runtimes must be an array");
  }
  for (const boost::json::value& item : field->get_array()) {
    if (!item.is_object()) {
      return common::Result<std::vector<RuntimeDescriptor>>::Failure(
          "runtimes entries must be objects");
    }
    const boost::json::object& object = item.as_object();
    auto name = GetStringField(object, "name");
    if (!name.ok() || !IsValidResourceName(name.value())) {
      return common::Result<std::vector<RuntimeDescriptor>>::Failure(
          "runtime name is invalid");
    }
    auto version = GetInt64Field(object, "protocol_version");
    if (!version.ok() || version.value() < 1 || version.value() > 1000000) {
      return common::Result<std::vector<RuntimeDescriptor>>::Failure(
          "runtime protocol_version is invalid");
    }
    const boost::json::value* available = object.if_contains("available");
    if (available == nullptr || !available->is_bool()) {
      return common::Result<std::vector<RuntimeDescriptor>>::Failure(
          "runtime available must be a boolean");
    }
    auto agent_name = GetOptionalStringField(object, "agent_name");
    if (!agent_name.ok()) {
      return common::Result<std::vector<RuntimeDescriptor>>::Failure(
          agent_name.error());
    }
    auto agent_version = GetOptionalStringField(object, "agent_version");
    if (!agent_version.ok()) {
      return common::Result<std::vector<RuntimeDescriptor>>::Failure(
          agent_version.error());
    }
    RuntimeDescriptor descriptor;
    descriptor.name = std::move(name).TakeValue();
    descriptor.protocol_version = static_cast<int>(version.value());
    descriptor.available = available->get_bool();
    descriptor.agent_name = std::move(agent_name).TakeValue();
    descriptor.agent_version = std::move(agent_version).TakeValue();
    auto adapter = GetOptionalStringField(object, "adapter");
    if (!adapter.ok()) {
      return common::Result<std::vector<RuntimeDescriptor>>::Failure(
          adapter.error());
    }
    descriptor.adapter = std::move(adapter).TakeValue();
    const boost::json::value* capabilities = object.if_contains("capabilities");
    if (capabilities != nullptr) {
      if (!capabilities->is_object()) {
        return common::Result<std::vector<RuntimeDescriptor>>::Failure(
            "runtime capabilities must be an object");
      }
      auto parsed =
          ParseSessionCapabilities(capabilities->get_object());
      if (!parsed.ok()) {
        return common::Result<std::vector<RuntimeDescriptor>>::Failure(
            parsed.error());
      }
      descriptor.capabilities =
          std::move(parsed).TakeValue();
    }
    runtimes.push_back(std::move(descriptor));
  }
  return common::Result<std::vector<RuntimeDescriptor>>::Success(
      std::move(runtimes));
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
  auto repositories = ParseRepositories(message);
  if (!repositories.ok()) {
    return common::Result<Hello>::Failure(repositories.error());
  }
  parsed.repositories = std::move(repositories).TakeValue();
  auto runtimes = ParseRuntimes(message);
  if (!runtimes.ok()) {
    return common::Result<Hello>::Failure(runtimes.error());
  }
  parsed.runtimes = std::move(runtimes).TakeValue();
  auto resume_cursors = ParseCursorMap(message, "resume_cursors");
  if (!resume_cursors.ok()) {
    return common::Result<Hello>::Failure(resume_cursors.error());
  }
  parsed.resume_cursors = std::move(resume_cursors).TakeValue();
  auto item_cursors = ParseCursorMap(message, "item_cursors");
  if (!item_cursors.ok()) {
    return common::Result<Hello>::Failure(item_cursors.error());
  }
  parsed.item_cursors = std::move(item_cursors).TakeValue();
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
  boost::json::array repositories;
  for (const RepositoryDescriptor& repository : hello.repositories) {
    boost::json::object item;
    item["name"] = repository.name;
    item["default_base_ref"] = repository.default_base_ref;
    repositories.push_back(std::move(item));
  }
  object["repositories"] = std::move(repositories);
  boost::json::array runtimes;
  for (const RuntimeDescriptor& runtime : hello.runtimes) {
    boost::json::object item;
    item["name"] = runtime.name;
    item["protocol_version"] = runtime.protocol_version;
    item["available"] = runtime.available;
    if (!runtime.agent_name.empty()) {
      item["agent_name"] = runtime.agent_name;
    }
    if (!runtime.agent_version.empty()) {
      item["agent_version"] = runtime.agent_version;
    }
    if (!runtime.adapter.empty()) {
      item["adapter"] = runtime.adapter;
    }
    if (runtime.capabilities.has_value()) {
      item["capabilities"] =
          SessionCapabilitiesToJson(*runtime.capabilities);
    }
    runtimes.push_back(std::move(item));
  }
  object["runtimes"] = std::move(runtimes);
  boost::json::object resume_cursors;
  for (const auto& [session_id, cursor] : hello.resume_cursors) {
    resume_cursors[session_id] = cursor;
  }
  object["resume_cursors"] = std::move(resume_cursors);
  boost::json::object item_cursors;
  for (const auto& [session_id, cursor] : hello.item_cursors) {
    item_cursors[session_id] = cursor;
  }
  object["item_cursors"] = std::move(item_cursors);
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
  auto task_id = GetInt64Field(object, "task_id");
  if (!task_id.ok()) {
    return common::Result<GateInfo>::Failure(task_id.error());
  }
  if (task_id.value() < 0) {
    return common::Result<GateInfo>::Failure("task_id must be >= 0");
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

boost::json::object SessionItemToJson(const SessionItem& item) {
  boost::json::object object;
  object["item_id"] = item.item_id;
  object["item_seq"] = item.item_seq;
  if (!item.turn_id.empty()) {
    object["turn_id"] = item.turn_id;
  }
  object["kind"] = item.kind;
  object["payload"] = item.payload;
  object["completed"] = item.completed;
  object["truncated"] = item.truncated;
  return object;
}

common::Result<SessionItem> ParseSessionItem(
    const boost::json::object& object) {
  SessionItem item;
  auto item_id = GetStringField(object, "item_id");
  if (!item_id.ok() || item_id.value().empty() ||
      item_id.value().size() > 256) {
    return common::Result<SessionItem>::Failure("item_id is invalid");
  }
  item.item_id = std::move(item_id).TakeValue();
  auto item_seq = GetPositiveInt64Field(object, "item_seq");
  if (!item_seq.ok()) {
    return common::Result<SessionItem>::Failure(item_seq.error());
  }
  item.item_seq = item_seq.value();
  auto turn_id = GetOptionalStringField(object, "turn_id");
  if (!turn_id.ok() || turn_id.value().size() > 128) {
    return common::Result<SessionItem>::Failure("turn_id is invalid");
  }
  item.turn_id = std::move(turn_id).TakeValue();
  auto kind = GetStringField(object, "kind");
  if (!kind.ok() || kind.value().empty() || kind.value().size() > 64) {
    return common::Result<SessionItem>::Failure("item kind is invalid");
  }
  item.kind = std::move(kind).TakeValue();
  auto payload = GetObjectField(object, "payload");
  if (!payload.ok()) {
    return common::Result<SessionItem>::Failure(payload.error());
  }
  item.payload = std::move(payload).TakeValue();
  if (SerializeJson(boost::json::value(item.payload)).size() >
      kMaxSessionItemPayloadBytes) {
    return common::Result<SessionItem>::Failure(
        "item payload exceeds maximum size");
  }
  auto completed = GetBoolField(object, "completed");
  if (!completed.ok()) {
    return common::Result<SessionItem>::Failure(completed.error());
  }
  item.completed = completed.value();
  if (const boost::json::value* truncated = object.if_contains("truncated")) {
    if (!truncated->is_bool()) {
      return common::Result<SessionItem>::Failure(
          "truncated must be a boolean");
    }
    item.truncated = truncated->get_bool();
  }
  return common::Result<SessionItem>::Success(std::move(item));
}

std::string BuildManagedSessionCreate(
    const ManagedSessionCreateRequest& request,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kManagedSessionCreate;
  object["session_id"] = request.session_id;
  object["workspace_id"] = request.workspace_id;
  object["workspace_kind"] = request.workspace_kind;
  if (!request.repo.empty()) {
    object["repo"] = request.repo;
  }
  if (!request.base_ref.empty()) {
    object["base_ref"] = request.base_ref;
  }
  if (!request.branch.empty()) {
    object["branch"] = request.branch;
  }
  object["runtime"] = request.runtime;
  if (!request.resume_history_session_id.empty()) {
    object["resume_history_session_id"] = request.resume_history_session_id;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<ManagedSessionCreateRequest> ParseManagedSessionCreate(
    const boost::json::object& message) {
  ManagedSessionCreateRequest request;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<ManagedSessionCreateRequest>::Failure(
        "invalid session_id");
  }
  request.session_id = std::move(session_id).TakeValue();
  auto workspace_id = GetPositiveInt64Field(message, "workspace_id");
  if (!workspace_id.ok()) {
    return common::Result<ManagedSessionCreateRequest>::Failure(
        workspace_id.error());
  }
  request.workspace_id = workspace_id.value();
  auto kind = GetStringField(message, "workspace_kind");
  if (!kind.ok() || (kind.value() != "git" && kind.value() != "scratch")) {
    return common::Result<ManagedSessionCreateRequest>::Failure(
        "workspace_kind must be git or scratch");
  }
  request.workspace_kind = std::move(kind).TakeValue();
  auto repo = GetOptionalStringField(message, "repo");
  if (!repo.ok()) {
    return common::Result<ManagedSessionCreateRequest>::Failure(repo.error());
  }
  request.repo = std::move(repo).TakeValue();
  auto base_ref = GetOptionalStringField(message, "base_ref");
  if (!base_ref.ok()) {
    return common::Result<ManagedSessionCreateRequest>::Failure(
        base_ref.error());
  }
  request.base_ref = std::move(base_ref).TakeValue();
  auto branch = GetOptionalStringField(message, "branch");
  if (!branch.ok()) {
    return common::Result<ManagedSessionCreateRequest>::Failure(
        branch.error());
  }
  request.branch = std::move(branch).TakeValue();
  if (!request.branch.empty()) {
    if (request.branch.size() > 256 ||
        !request.branch.starts_with("agent/") ||
        request.branch.find("..") != std::string::npos ||
        request.branch.ends_with("/") ||
        request.branch.ends_with(".") ||
        request.branch.ends_with(".lock")) {
      return common::Result<ManagedSessionCreateRequest>::Failure(
          "invalid branch");
    }
    for (const char c : request.branch) {
      const unsigned char byte = static_cast<unsigned char>(c);
      if (byte <= 0x20 || byte == 0x7f || c == '\\' || c == '~' ||
          c == '^' || c == ':' || c == '?' || c == '*' || c == '[') {
        return common::Result<ManagedSessionCreateRequest>::Failure(
            "invalid branch");
      }
    }
  }
  if (request.workspace_kind == "git") {
    if (!IsValidResourceName(request.repo)) {
      return common::Result<ManagedSessionCreateRequest>::Failure(
          "git workspace requires a valid repo");
    }
    if (request.base_ref.empty() || request.base_ref.size() > 256) {
      return common::Result<ManagedSessionCreateRequest>::Failure(
          "git workspace requires a valid base_ref");
    }
  } else if (!request.repo.empty() || !request.base_ref.empty()) {
    return common::Result<ManagedSessionCreateRequest>::Failure(
        "scratch workspace must not specify repo or base_ref");
  }
  auto runtime = GetStringField(message, "runtime");
  if (!runtime.ok() || !IsValidResourceName(runtime.value())) {
    return common::Result<ManagedSessionCreateRequest>::Failure(
        "invalid runtime");
  }
  request.runtime = std::move(runtime).TakeValue();
  auto resume_history_session_id =
      GetOptionalStringField(message, "resume_history_session_id");
  if (!resume_history_session_id.ok()) {
    return common::Result<ManagedSessionCreateRequest>::Failure(
        resume_history_session_id.error());
  }
  request.resume_history_session_id =
      std::move(resume_history_session_id).TakeValue();
  if (!request.resume_history_session_id.empty() &&
      (!IsValidResourceName(request.resume_history_session_id) ||
       request.resume_history_session_id.size() > 128)) {
    return common::Result<ManagedSessionCreateRequest>::Failure(
        "invalid resume_history_session_id");
  }
  return common::Result<ManagedSessionCreateRequest>::Success(
      std::move(request));
}

std::string BuildManagedSessionCreated(
    const ManagedSessionCreated& result, std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kManagedSessionCreated;
  object["session_id"] = result.session_id;
  object["workspace_id"] = result.workspace_id;
  object["workspace_kind"] = result.workspace_kind;
  object["repo"] = result.repo;
  object["base_ref"] = result.base_ref;
  object["branch"] = result.branch;
  object["head_commit"] = result.head_commit;
  object["runtime"] = result.runtime;
  object["runtime_protocol_version"] = result.runtime_protocol_version;
  if (!result.agent_name.empty()) {
    object["agent_name"] = result.agent_name;
  }
  if (!result.agent_version.empty()) {
    object["agent_version"] = result.agent_version;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<ManagedSessionCreated> ParseManagedSessionCreated(
    const boost::json::object& message) {
  ManagedSessionCreated result;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<ManagedSessionCreated>::Failure(
        "invalid session_id");
  }
  result.session_id = std::move(session_id).TakeValue();
  auto workspace_id = GetPositiveInt64Field(message, "workspace_id");
  if (!workspace_id.ok()) {
    return common::Result<ManagedSessionCreated>::Failure(
        workspace_id.error());
  }
  result.workspace_id = workspace_id.value();
  auto kind = GetStringField(message, "workspace_kind");
  if (!kind.ok() || (kind.value() != "git" && kind.value() != "scratch")) {
    return common::Result<ManagedSessionCreated>::Failure(
        "workspace_kind must be git or scratch");
  }
  result.workspace_kind = std::move(kind).TakeValue();
  auto repo = GetOptionalStringField(message, "repo");
  if (!repo.ok()) {
    return common::Result<ManagedSessionCreated>::Failure(repo.error());
  }
  result.repo = std::move(repo).TakeValue();
  auto base_ref = GetOptionalStringField(message, "base_ref");
  if (!base_ref.ok()) {
    return common::Result<ManagedSessionCreated>::Failure(base_ref.error());
  }
  result.base_ref = std::move(base_ref).TakeValue();
  auto branch = GetOptionalStringField(message, "branch");
  if (!branch.ok()) {
    return common::Result<ManagedSessionCreated>::Failure(branch.error());
  }
  result.branch = std::move(branch).TakeValue();
  auto head = GetOptionalStringField(message, "head_commit");
  if (!head.ok()) {
    return common::Result<ManagedSessionCreated>::Failure(head.error());
  }
  result.head_commit = std::move(head).TakeValue();
  auto runtime = GetStringField(message, "runtime");
  if (!runtime.ok() || !IsValidResourceName(runtime.value())) {
    return common::Result<ManagedSessionCreated>::Failure("invalid runtime");
  }
  result.runtime = std::move(runtime).TakeValue();
  auto version = GetInt64Field(message, "runtime_protocol_version");
  if (!version.ok() || version.value() < 1 || version.value() > 1000000) {
    return common::Result<ManagedSessionCreated>::Failure(
        "invalid runtime_protocol_version");
  }
  result.runtime_protocol_version = static_cast<int>(version.value());
  if (result.workspace_kind == "git" &&
      (result.branch.empty() || result.head_commit.empty())) {
    return common::Result<ManagedSessionCreated>::Failure(
        "git workspace result requires branch and head_commit");
  }
  auto agent_name = GetOptionalStringField(message, "agent_name");
  if (!agent_name.ok()) {
    return common::Result<ManagedSessionCreated>::Failure(agent_name.error());
  }
  result.agent_name = std::move(agent_name).TakeValue();
  auto agent_version = GetOptionalStringField(message, "agent_version");
  if (!agent_version.ok()) {
    return common::Result<ManagedSessionCreated>::Failure(
        agent_version.error());
  }
  result.agent_version = std::move(agent_version).TakeValue();
  return common::Result<ManagedSessionCreated>::Success(std::move(result));
}

std::string BuildManagedSessionPrompt(
    const ManagedSessionPromptRequest& request,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kManagedSessionPrompt;
  object["session_id"] = request.session_id;
  object["turn_id"] = request.turn_id;
  object["prompt"] = request.prompt;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<ManagedSessionPromptRequest> ParseManagedSessionPrompt(
    const boost::json::object& message) {
  ManagedSessionPromptRequest request;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<ManagedSessionPromptRequest>::Failure(
        "invalid session_id");
  }
  request.session_id = std::move(session_id).TakeValue();
  auto turn_id = GetStringField(message, "turn_id");
  if (!turn_id.ok() || !IsValidResourceName(turn_id.value())) {
    return common::Result<ManagedSessionPromptRequest>::Failure(
        "invalid turn_id");
  }
  request.turn_id = std::move(turn_id).TakeValue();
  auto prompt = GetStringField(message, "prompt");
  if (!prompt.ok() || prompt.value().empty() ||
      prompt.value().size() > kMaxPromptBytes) {
    return common::Result<ManagedSessionPromptRequest>::Failure(
        "invalid prompt");
  }
  request.prompt = std::move(prompt).TakeValue();
  return common::Result<ManagedSessionPromptRequest>::Success(
      std::move(request));
}

std::string BuildManagedSessionPromptAccepted(
    const ManagedSessionActionAccepted& accepted,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kManagedSessionPromptAccepted;
  object["session_id"] = accepted.session_id;
  object["turn_id"] = accepted.turn_id;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<ManagedSessionActionAccepted>
ParseManagedSessionPromptAccepted(const boost::json::object& message) {
  ManagedSessionActionAccepted accepted;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<ManagedSessionActionAccepted>::Failure(
        "invalid session_id");
  }
  accepted.session_id = std::move(session_id).TakeValue();
  auto turn_id = GetStringField(message, "turn_id");
  if (!turn_id.ok() || !IsValidResourceName(turn_id.value())) {
    return common::Result<ManagedSessionActionAccepted>::Failure(
        "invalid turn_id");
  }
  accepted.turn_id = std::move(turn_id).TakeValue();
  return common::Result<ManagedSessionActionAccepted>::Success(
      std::move(accepted));
}

std::string BuildManagedSessionCancel(
    const ManagedSessionCancelRequest& request,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kManagedSessionCancel;
  object["session_id"] = request.session_id;
  if (!request.turn_id.empty()) {
    object["turn_id"] = request.turn_id;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<ManagedSessionCancelRequest> ParseManagedSessionCancel(
    const boost::json::object& message) {
  ManagedSessionCancelRequest request;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<ManagedSessionCancelRequest>::Failure(
        "invalid session_id");
  }
  request.session_id = std::move(session_id).TakeValue();
  auto turn_id = GetOptionalStringField(message, "turn_id");
  if (!turn_id.ok()) {
    return common::Result<ManagedSessionCancelRequest>::Failure(
        turn_id.error());
  }
  if (!turn_id.value().empty() && !IsValidResourceName(turn_id.value())) {
    return common::Result<ManagedSessionCancelRequest>::Failure(
        "invalid turn_id");
  }
  request.turn_id = std::move(turn_id).TakeValue();
  return common::Result<ManagedSessionCancelRequest>::Success(
      std::move(request));
}

std::string BuildManagedSessionCancelAccepted(
    const ManagedSessionActionAccepted& accepted,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kManagedSessionCancelAccepted;
  object["session_id"] = accepted.session_id;
  if (!accepted.turn_id.empty()) {
    object["turn_id"] = accepted.turn_id;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<ManagedSessionActionAccepted>
ParseManagedSessionCancelAccepted(const boost::json::object& message) {
  ManagedSessionActionAccepted accepted;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<ManagedSessionActionAccepted>::Failure(
        "invalid session_id");
  }
  accepted.session_id = std::move(session_id).TakeValue();
  auto turn_id = GetOptionalStringField(message, "turn_id");
  if (!turn_id.ok()) {
    return common::Result<ManagedSessionActionAccepted>::Failure(
        turn_id.error());
  }
  accepted.turn_id = std::move(turn_id).TakeValue();
  return common::Result<ManagedSessionActionAccepted>::Success(
      std::move(accepted));
}

std::string BuildManagedSessionClose(
    const ManagedSessionCloseRequest& request,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kManagedSessionClose;
  object["session_id"] = request.session_id;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<ManagedSessionCloseRequest> ParseManagedSessionClose(
    const boost::json::object& message) {
  ManagedSessionCloseRequest request;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<ManagedSessionCloseRequest>::Failure(
        "invalid session_id");
  }
  request.session_id = std::move(session_id).TakeValue();
  return common::Result<ManagedSessionCloseRequest>::Success(
      std::move(request));
}

std::string BuildManagedSessionClosed(
    const ManagedSessionClosed& closed, std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kManagedSessionClosed;
  object["session_id"] = closed.session_id;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<ManagedSessionClosed> ParseManagedSessionClosed(
    const boost::json::object& message) {
  ManagedSessionClosed closed;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<ManagedSessionClosed>::Failure(
        "invalid session_id");
  }
  closed.session_id = std::move(session_id).TakeValue();
  return common::Result<ManagedSessionClosed>::Success(std::move(closed));
}

std::string BuildSessionItemUpsert(const SessionItemUpsert& upsert) {
  boost::json::object object;
  object["type"] = message_type::kSessionItemUpsert;
  object["session_id"] = upsert.session_id;
  object["outbox_seq"] = upsert.outbox_seq;
  object["item"] = SessionItemToJson(upsert.item);
  return SerializeJson(object);
}

common::Result<SessionItemUpsert> ParseSessionItemUpsert(
    const boost::json::object& message) {
  SessionItemUpsert upsert;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<SessionItemUpsert>::Failure(
        "invalid session_id");
  }
  upsert.session_id = std::move(session_id).TakeValue();
  auto outbox_seq = GetPositiveInt64Field(message, "outbox_seq");
  if (!outbox_seq.ok()) {
    return common::Result<SessionItemUpsert>::Failure(outbox_seq.error());
  }
  upsert.outbox_seq = outbox_seq.value();
  auto item = GetObjectField(message, "item");
  if (!item.ok()) {
    return common::Result<SessionItemUpsert>::Failure(item.error());
  }
  auto parsed = ParseSessionItem(item.value());
  if (!parsed.ok()) {
    return common::Result<SessionItemUpsert>::Failure(parsed.error());
  }
  upsert.item = std::move(parsed).TakeValue();
  return common::Result<SessionItemUpsert>::Success(std::move(upsert));
}

std::string BuildSessionItemAck(const SessionItemAck& ack,
                                std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kSessionItemAck;
  object["session_id"] = ack.session_id;
  object["acked_outbox_seq"] = ack.acked_outbox_seq;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<SessionItemAck> ParseSessionItemAck(
    const boost::json::object& message) {
  SessionItemAck ack;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<SessionItemAck>::Failure("invalid session_id");
  }
  ack.session_id = std::move(session_id).TakeValue();
  auto acked = GetInt64Field(message, "acked_outbox_seq");
  if (!acked.ok() || acked.value() < 0) {
    return common::Result<SessionItemAck>::Failure(
        "invalid acked_outbox_seq");
  }
  ack.acked_outbox_seq = acked.value();
  return common::Result<SessionItemAck>::Success(std::move(ack));
}

std::string BuildSessionDelta(const SessionDelta& delta) {
  boost::json::object object;
  object["type"] = message_type::kSessionDelta;
  object["session_id"] = delta.session_id;
  if (!delta.turn_id.empty()) {
    object["turn_id"] = delta.turn_id;
  }
  object["item_id"] = delta.item_id;
  object["item_seq"] = delta.item_seq;
  object["kind"] = delta.kind;
  object["delta"] = delta.delta;
  return SerializeJson(object);
}

common::Result<SessionDelta> ParseSessionDelta(
    const boost::json::object& message) {
  SessionDelta delta;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<SessionDelta>::Failure("invalid session_id");
  }
  delta.session_id = std::move(session_id).TakeValue();
  auto turn_id = GetOptionalStringField(message, "turn_id");
  if (!turn_id.ok()) {
    return common::Result<SessionDelta>::Failure(turn_id.error());
  }
  delta.turn_id = std::move(turn_id).TakeValue();
  auto item_id = GetStringField(message, "item_id");
  if (!item_id.ok() || item_id.value().empty()) {
    return common::Result<SessionDelta>::Failure("invalid item_id");
  }
  delta.item_id = std::move(item_id).TakeValue();
  auto item_seq = GetPositiveInt64Field(message, "item_seq");
  if (!item_seq.ok()) {
    return common::Result<SessionDelta>::Failure(item_seq.error());
  }
  delta.item_seq = item_seq.value();
  auto kind = GetStringField(message, "kind");
  if (!kind.ok() || kind.value().empty()) {
    return common::Result<SessionDelta>::Failure("invalid kind");
  }
  delta.kind = std::move(kind).TakeValue();
  auto text = GetStringField(message, "delta");
  if (!text.ok()) {
    return common::Result<SessionDelta>::Failure(text.error());
  }
  delta.delta = std::move(text).TakeValue();
  return common::Result<SessionDelta>::Success(std::move(delta));
}

std::string BuildSessionTurnCompleted(
    const SessionTurnCompleted& completed) {
  boost::json::object object;
  object["type"] = message_type::kSessionTurnCompleted;
  object["session_id"] = completed.session_id;
  object["turn_id"] = completed.turn_id;
  object["stop_reason"] = completed.stop_reason;
  if (!completed.error_code.empty()) {
    object["error_code"] = completed.error_code;
  }
  if (!completed.error_message.empty()) {
    object["error_message"] = completed.error_message;
  }
  return SerializeJson(object);
}

common::Result<SessionTurnCompleted> ParseSessionTurnCompleted(
    const boost::json::object& message) {
  SessionTurnCompleted completed;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<SessionTurnCompleted>::Failure(
        "invalid session_id");
  }
  completed.session_id = std::move(session_id).TakeValue();
  auto turn_id = GetStringField(message, "turn_id");
  if (!turn_id.ok() || !IsValidResourceName(turn_id.value())) {
    return common::Result<SessionTurnCompleted>::Failure("invalid turn_id");
  }
  completed.turn_id = std::move(turn_id).TakeValue();
  auto stop_reason = GetStringField(message, "stop_reason");
  if (!stop_reason.ok() || stop_reason.value().empty() ||
      stop_reason.value().size() > 64) {
    return common::Result<SessionTurnCompleted>::Failure(
        "invalid stop_reason");
  }
  completed.stop_reason = std::move(stop_reason).TakeValue();
  auto error_code = GetOptionalStringField(message, "error_code");
  if (!error_code.ok()) {
    return common::Result<SessionTurnCompleted>::Failure(error_code.error());
  }
  completed.error_code = std::move(error_code).TakeValue();
  auto error_message = GetOptionalStringField(message, "error_message");
  if (!error_message.ok()) {
    return common::Result<SessionTurnCompleted>::Failure(
        error_message.error());
  }
  completed.error_message = std::move(error_message).TakeValue();
  return common::Result<SessionTurnCompleted>::Success(
      std::move(completed));
}

std::string BuildSessionLost(const SessionLost& lost) {
  boost::json::object object;
  object["type"] = message_type::kSessionLost;
  object["session_id"] = lost.session_id;
  object["reason"] = lost.reason;
  if (!lost.message.empty()) {
    object["message"] = lost.message;
  }
  return SerializeJson(object);
}

common::Result<SessionLost> ParseSessionLost(
    const boost::json::object& message) {
  SessionLost lost;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<SessionLost>::Failure("invalid session_id");
  }
  lost.session_id = std::move(session_id).TakeValue();
  auto reason = GetStringField(message, "reason");
  if (!reason.ok() || reason.value().empty() || reason.value().size() > 128) {
    return common::Result<SessionLost>::Failure("invalid reason");
  }
  lost.reason = std::move(reason).TakeValue();
  auto text = GetOptionalStringField(message, "message");
  if (!text.ok() || text.value().size() > 1024) {
    return common::Result<SessionLost>::Failure("invalid message");
  }
  lost.message = std::move(text).TakeValue();
  return common::Result<SessionLost>::Success(std::move(lost));
}

std::string BuildPermissionRequestFrame(
    const PermissionRequest& request, std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kPermissionRequest;
  object["session_id"] = request.session_id;
  object["permission_id"] = request.permission_id;
  object["tool_call"] = request.tool_call;
  object["options"] = request.options;
  object["risk_reason"] = request.risk_reason;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<PermissionRequest> ParsePermissionRequest(
    const boost::json::object& message) {
  PermissionRequest request;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || !IsValidResourceName(session_id.value())) {
    return common::Result<PermissionRequest>::Failure("invalid session_id");
  }
  request.session_id = std::move(session_id).TakeValue();
  auto permission_id = GetStringField(message, "permission_id");
  if (!permission_id.ok() || permission_id.value().empty() ||
      permission_id.value().size() > 128) {
    return common::Result<PermissionRequest>::Failure(
        "invalid permission_id");
  }
  request.permission_id = std::move(permission_id).TakeValue();
  auto tool_call = GetObjectField(message, "tool_call");
  if (!tool_call.ok()) {
    return common::Result<PermissionRequest>::Failure(tool_call.error());
  }
  request.tool_call = std::move(tool_call).TakeValue();
  const boost::json::value* options = message.if_contains("options");
  if (options == nullptr || !options->is_array()) {
    return common::Result<PermissionRequest>::Failure(
        "options must be an array");
  }
  for (const boost::json::value& option : options->get_array()) {
    if (!option.is_object()) {
      return common::Result<PermissionRequest>::Failure(
          "options entries must be objects");
    }
    auto option_id = GetStringField(option.as_object(), "optionId");
    if (!option_id.ok() || option_id.value().empty()) {
      return common::Result<PermissionRequest>::Failure(
          "optionId is required for each option");
    }
  }
  request.options = options->get_array();
  auto risk_reason = GetStringField(message, "risk_reason");
  if (!risk_reason.ok() || risk_reason.value().empty() ||
      risk_reason.value().size() > 512) {
    return common::Result<PermissionRequest>::Failure(
        "invalid risk_reason");
  }
  request.risk_reason = std::move(risk_reason).TakeValue();
  return common::Result<PermissionRequest>::Success(std::move(request));
}

namespace {

struct WorkspaceTargetFields {
  std::int64_t workspace_id = 0;
  std::string workspace_kind;
  std::string repo;
};

common::Result<WorkspaceTargetFields> ParseWorkspaceTarget(
    const boost::json::object& message) {
  WorkspaceTargetFields target;
  auto workspace_id = GetPositiveInt64Field(message, "workspace_id");
  if (!workspace_id.ok()) {
    return common::Result<WorkspaceTargetFields>::Failure(
        workspace_id.error());
  }
  target.workspace_id = workspace_id.value();
  auto kind = GetStringField(message, "workspace_kind");
  if (!kind.ok() ||
      (kind.value() != "git" && kind.value() != "scratch")) {
    return common::Result<WorkspaceTargetFields>::Failure(
        "workspace_kind must be git or scratch");
  }
  target.workspace_kind = std::move(kind).TakeValue();
  auto repo = GetOptionalStringField(message, "repo");
  if (!repo.ok()) {
    return common::Result<WorkspaceTargetFields>::Failure(repo.error());
  }
  target.repo = std::move(repo).TakeValue();
  if (target.workspace_kind == "git") {
    if (!IsValidResourceName(target.repo)) {
      return common::Result<WorkspaceTargetFields>::Failure(
          "git workspace requires a valid repo");
    }
  } else if (!target.repo.empty()) {
    return common::Result<WorkspaceTargetFields>::Failure(
        "scratch workspace must not specify repo");
  }
  return common::Result<WorkspaceTargetFields>::Success(std::move(target));
}

common::Result<std::string> ParseWorkspaceOptionalPath(
    const boost::json::object& message) {
  auto path = GetOptionalStringField(message, "path");
  if (!path.ok()) {
    return common::Result<std::string>::Failure(path.error());
  }
  if (path.value().size() > kMaxWorkspacePathBytes) {
    return common::Result<std::string>::Failure("path is too long");
  }
  return path;
}

common::Result<std::string> ParseWorkspaceRequiredPath(
    const boost::json::object& message) {
  auto path = ParseWorkspaceOptionalPath(message);
  if (!path.ok()) {
    return path;
  }
  if (path.value().empty()) {
    return common::Result<std::string>::Failure("path is required");
  }
  return path;
}

common::Result<std::string> GetOptionalStringWithDefault(
    const boost::json::object& object, std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return common::Result<std::string>::Success({});
  }
  if (!value->is_string()) {
    return common::Result<std::string>::Failure(
        "field is not a string: " + std::string(key));
  }
  return common::Result<std::string>::Success(
      std::string(value->as_string()));
}

bool GetOptionalBool(const boost::json::object& object, std::string_view key,
                     bool* out) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return true;
  }
  if (!value->is_bool()) {
    return false;
  }
  *out = value->get_bool();
  return true;
}

bool GetOptionalInt64(const boost::json::object& object, std::string_view key,
                      std::int64_t* out) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return true;
  }
  if (value->is_int64()) {
    *out = value->get_int64();
    return true;
  }
  if (value->is_uint64() &&
      value->get_uint64() <=
          static_cast<std::uint64_t>(
              std::numeric_limits<std::int64_t>::max())) {
    *out = static_cast<std::int64_t>(value->get_uint64());
    return true;
  }
  return false;
}

common::Result<bool> GetWorkspaceResultStatus(
    const boost::json::object& message, std::int64_t* workspace_id,
    std::string* code, std::string* error_message) {
  auto ok = GetBoolField(message, "ok");
  if (!ok.ok()) {
    return common::Result<bool>::Failure(ok.error());
  }
  auto id = GetPositiveInt64Field(message, "workspace_id");
  if (!id.ok()) {
    return common::Result<bool>::Failure(id.error());
  }
  *workspace_id = id.value();
  auto code_value = GetOptionalStringWithDefault(message, "code");
  if (!code_value.ok()) {
    return common::Result<bool>::Failure(code_value.error());
  }
  auto message_value = GetOptionalStringWithDefault(message, "message");
  if (!message_value.ok()) {
    return common::Result<bool>::Failure(message_value.error());
  }
  *code = std::move(code_value).TakeValue();
  *error_message = std::move(message_value).TakeValue();
  if (!ok.value() && code->empty()) {
    return common::Result<bool>::Failure(
        "failed workspace result requires code");
  }
  return ok;
}

std::string BuildWorkspaceTargetFrame(
    std::string_view type, std::int64_t workspace_id,
    std::string_view workspace_kind, std::string_view repo,
    std::string_view path, std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = type;
  object["workspace_id"] = workspace_id;
  object["workspace_kind"] = workspace_kind;
  if (!repo.empty()) {
    object["repo"] = repo;
  }
  if (!path.empty()) {
    object["path"] = path;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

}  // namespace

std::string BuildWorkspaceList(const WorkspaceListRequest& request,
                               std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kWorkspaceList;
  object["workspace_id"] = request.workspace_id;
  object["workspace_kind"] = request.workspace_kind;
  if (!request.repo.empty()) {
    object["repo"] = request.repo;
  }
  if (!request.path.empty()) {
    object["path"] = request.path;
  }
  object["depth"] = request.depth;
  object["limit"] = request.limit;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<WorkspaceListRequest> ParseWorkspaceList(
    const boost::json::object& message) {
  auto target = ParseWorkspaceTarget(message);
  if (!target.ok()) {
    return common::Result<WorkspaceListRequest>::Failure(target.error());
  }
  auto path = ParseWorkspaceOptionalPath(message);
  if (!path.ok()) {
    return common::Result<WorkspaceListRequest>::Failure(path.error());
  }
  WorkspaceListRequest request;
  request.workspace_id = target.value().workspace_id;
  request.workspace_kind = std::move(target.value().workspace_kind);
  request.repo = std::move(target.value().repo);
  request.path = std::move(path).TakeValue();
  std::int64_t depth = 1;
  if (!GetOptionalInt64(message, "depth", &depth) || depth < 1 ||
      depth > kMaxWorkspaceTreeDepth) {
    return common::Result<WorkspaceListRequest>::Failure(
        "depth is invalid");
  }
  request.depth = static_cast<int>(depth);
  std::int64_t limit = 200;
  if (!GetOptionalInt64(message, "limit", &limit) || limit < 1 ||
      limit > kMaxWorkspaceTreeEntries) {
    return common::Result<WorkspaceListRequest>::Failure(
        "limit is invalid");
  }
  request.limit = static_cast<int>(limit);
  return common::Result<WorkspaceListRequest>::Success(std::move(request));
}

std::string BuildWorkspaceListed(const WorkspaceListResult& result,
                                 std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kWorkspaceListed;
  object["ok"] = result.ok;
  object["workspace_id"] = result.workspace_id;
  if (!result.ok) {
    object["code"] = result.code;
    object["message"] = result.message;
  } else {
    object["path"] = result.path;
    object["depth"] = result.depth;
    object["entry_limit"] = result.entry_limit;
    object["truncated"] = result.truncated;
    boost::json::array entries;
    for (const WorkspaceEntry& entry : result.entries) {
      boost::json::object entry_object;
      entry_object["path"] = entry.path;
      entry_object["name"] = entry.name;
      entry_object["type"] = entry.type;
      entry_object["size"] = entry.size;
      entry_object["symlink"] = entry.symlink;
      entries.push_back(std::move(entry_object));
    }
    object["entries"] = std::move(entries);
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<WorkspaceListResult> ParseWorkspaceListed(
    const boost::json::object& message) {
  WorkspaceListResult result;
  auto ok = GetWorkspaceResultStatus(message, &result.workspace_id,
                                     &result.code, &result.message);
  if (!ok.ok()) {
    return common::Result<WorkspaceListResult>::Failure(ok.error());
  }
  result.ok = ok.value();
  if (!result.ok) {
    return common::Result<WorkspaceListResult>::Success(std::move(result));
  }
  auto path = GetOptionalStringWithDefault(message, "path");
  if (!path.ok()) {
    return common::Result<WorkspaceListResult>::Failure(path.error());
  }
  result.path = std::move(path).TakeValue();
  std::int64_t depth = 1;
  if (!GetOptionalInt64(message, "depth", &depth) || depth < 1 ||
      depth > kMaxWorkspaceTreeDepth) {
    return common::Result<WorkspaceListResult>::Failure(
        "invalid depth in workspace_listed");
  }
  result.depth = static_cast<int>(depth);
  std::int64_t entry_limit = 200;
  if (!GetOptionalInt64(message, "entry_limit", &entry_limit) ||
      entry_limit < 1 || entry_limit > kMaxWorkspaceTreeEntries) {
    return common::Result<WorkspaceListResult>::Failure(
        "invalid entry_limit in workspace_listed");
  }
  result.entry_limit = static_cast<int>(entry_limit);
  if (!GetOptionalBool(message, "truncated", &result.truncated)) {
    return common::Result<WorkspaceListResult>::Failure(
        "truncated must be a boolean");
  }
  const boost::json::value* entries_value = message.if_contains("entries");
  if (entries_value == nullptr || !entries_value->is_array()) {
    return common::Result<WorkspaceListResult>::Failure(
        "entries must be an array");
  }
  for (const boost::json::value& item : entries_value->get_array()) {
    if (!item.is_object()) {
      return common::Result<WorkspaceListResult>::Failure(
          "workspace entry must be an object");
    }
    const boost::json::object& object = item.as_object();
    WorkspaceEntry entry;
    auto entry_path = GetStringField(object, "path");
    if (!entry_path.ok() || entry_path.value().empty()) {
      return common::Result<WorkspaceListResult>::Failure(
          "workspace entry path is invalid");
    }
    entry.path = std::move(entry_path).TakeValue();
    auto name = GetStringField(object, "name");
    if (!name.ok() || name.value().empty()) {
      return common::Result<WorkspaceListResult>::Failure(
          "workspace entry name is invalid");
    }
    entry.name = std::move(name).TakeValue();
    auto type = GetStringField(object, "type");
    if (!type.ok() || type.value().empty()) {
      return common::Result<WorkspaceListResult>::Failure(
          "workspace entry type is invalid");
    }
    entry.type = std::move(type).TakeValue();
    if (!GetOptionalInt64(object, "size", &entry.size) ||
        entry.size < 0) {
      return common::Result<WorkspaceListResult>::Failure(
          "workspace entry size is invalid");
    }
    if (!GetOptionalBool(object, "symlink", &entry.symlink)) {
      return common::Result<WorkspaceListResult>::Failure(
          "workspace entry symlink must be a boolean");
    }
    result.entries.push_back(std::move(entry));
  }
  return common::Result<WorkspaceListResult>::Success(std::move(result));
}

std::string BuildWorkspaceRead(const WorkspaceReadRequest& request,
                               std::string_view correlation_id) {
  return BuildWorkspaceTargetFrame(message_type::kWorkspaceRead,
                                   request.workspace_id,
                                   request.workspace_kind, request.repo,
                                   request.path, correlation_id);
}

common::Result<WorkspaceReadRequest> ParseWorkspaceRead(
    const boost::json::object& message) {
  auto target = ParseWorkspaceTarget(message);
  if (!target.ok()) {
    return common::Result<WorkspaceReadRequest>::Failure(target.error());
  }
  auto path = ParseWorkspaceRequiredPath(message);
  if (!path.ok()) {
    return common::Result<WorkspaceReadRequest>::Failure(path.error());
  }
  WorkspaceReadRequest request;
  request.workspace_id = target.value().workspace_id;
  request.workspace_kind = std::move(target.value().workspace_kind);
  request.repo = std::move(target.value().repo);
  request.path = std::move(path).TakeValue();
  return common::Result<WorkspaceReadRequest>::Success(
      std::move(request));
}

std::string BuildWorkspaceReadResult(const WorkspaceReadResult& result,
                                     std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kWorkspaceReadResult;
  object["ok"] = result.ok;
  object["workspace_id"] = result.workspace_id;
  if (!result.ok) {
    object["code"] = result.code;
    object["message"] = result.message;
  }
  object["path"] = result.path;
  object["size"] = result.size;
  object["encoding"] = result.encoding;
  object["binary"] = result.binary;
  object["too_large"] = result.too_large;
  object["truncated"] = result.truncated;
  object["max_bytes"] = result.max_bytes;
  if (result.ok) {
    object["content"] = result.content;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<WorkspaceReadResult> ParseWorkspaceReadResult(
    const boost::json::object& message) {
  WorkspaceReadResult result;
  auto ok = GetWorkspaceResultStatus(message, &result.workspace_id,
                                     &result.code, &result.message);
  if (!ok.ok()) {
    return common::Result<WorkspaceReadResult>::Failure(ok.error());
  }
  result.ok = ok.value();
  auto path = GetOptionalStringWithDefault(message, "path");
  if (!path.ok()) {
    return common::Result<WorkspaceReadResult>::Failure(path.error());
  }
  result.path = std::move(path).TakeValue();
  auto encoding = GetOptionalStringWithDefault(message, "encoding");
  if (!encoding.ok()) {
    return common::Result<WorkspaceReadResult>::Failure(encoding.error());
  }
  result.encoding = std::move(encoding).TakeValue();
  auto content = GetOptionalStringWithDefault(message, "content");
  if (!content.ok()) {
    return common::Result<WorkspaceReadResult>::Failure(content.error());
  }
  result.content = std::move(content).TakeValue();
  if (!GetOptionalInt64(message, "size", &result.size) ||
      result.size < 0) {
    return common::Result<WorkspaceReadResult>::Failure(
        "invalid size in workspace_read_result");
  }
  if (!GetOptionalInt64(message, "max_bytes", &result.max_bytes) ||
      result.max_bytes < 0) {
    return common::Result<WorkspaceReadResult>::Failure(
        "invalid max_bytes in workspace_read_result");
  }
  if (!GetOptionalBool(message, "binary", &result.binary) ||
      !GetOptionalBool(message, "too_large", &result.too_large) ||
      !GetOptionalBool(message, "truncated", &result.truncated)) {
    return common::Result<WorkspaceReadResult>::Failure(
        "workspace read flags must be booleans");
  }
  if (!result.ok && result.content.size() > 0) {
    return common::Result<WorkspaceReadResult>::Failure(
        "failed workspace read must not include content");
  }
  return common::Result<WorkspaceReadResult>::Success(std::move(result));
}

std::string BuildWorkspaceGitStatus(
    const WorkspaceGitStatusRequest& request,
    std::string_view correlation_id) {
  return BuildWorkspaceTargetFrame(message_type::kWorkspaceGitStatus,
                                   request.workspace_id,
                                   request.workspace_kind, request.repo,
                                   request.path, correlation_id);
}

common::Result<WorkspaceGitStatusRequest> ParseWorkspaceGitStatus(
    const boost::json::object& message) {
  auto target = ParseWorkspaceTarget(message);
  if (!target.ok()) {
    return common::Result<WorkspaceGitStatusRequest>::Failure(
        target.error());
  }
  auto path = ParseWorkspaceOptionalPath(message);
  if (!path.ok()) {
    return common::Result<WorkspaceGitStatusRequest>::Failure(path.error());
  }
  WorkspaceGitStatusRequest request;
  request.workspace_id = target.value().workspace_id;
  request.workspace_kind = std::move(target.value().workspace_kind);
  request.repo = std::move(target.value().repo);
  request.path = std::move(path).TakeValue();
  return common::Result<WorkspaceGitStatusRequest>::Success(
      std::move(request));
}

std::string BuildWorkspaceGitStatusResult(
    const WorkspaceGitStatusResult& result,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kWorkspaceGitStatusResult;
  object["ok"] = result.ok;
  object["workspace_id"] = result.workspace_id;
  if (!result.ok) {
    object["code"] = result.code;
    object["message"] = result.message;
  } else {
    object["path"] = result.path;
    object["clean"] = result.clean;
    object["truncated"] = result.truncated;
    boost::json::array entries;
    for (const WorkspaceGitStatusEntry& entry : result.entries) {
      boost::json::object entry_object;
      entry_object["path"] = entry.path;
      entry_object["state"] = entry.state;
      if (!entry.index_status.empty()) {
        entry_object["index_status"] = entry.index_status;
      }
      if (!entry.worktree_status.empty()) {
        entry_object["worktree_status"] = entry.worktree_status;
      }
      if (!entry.original_path.empty()) {
        entry_object["original_path"] = entry.original_path;
      }
      entry_object["untracked"] = entry.untracked;
      entries.push_back(std::move(entry_object));
    }
    object["entries"] = std::move(entries);
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<WorkspaceGitStatusResult> ParseWorkspaceGitStatusResult(
    const boost::json::object& message) {
  WorkspaceGitStatusResult result;
  auto ok = GetWorkspaceResultStatus(message, &result.workspace_id,
                                     &result.code, &result.message);
  if (!ok.ok()) {
    return common::Result<WorkspaceGitStatusResult>::Failure(ok.error());
  }
  result.ok = ok.value();
  if (!result.ok) {
    return common::Result<WorkspaceGitStatusResult>::Success(
        std::move(result));
  }
  auto path = GetOptionalStringWithDefault(message, "path");
  if (!path.ok()) {
    return common::Result<WorkspaceGitStatusResult>::Failure(path.error());
  }
  result.path = std::move(path).TakeValue();
  if (!GetOptionalBool(message, "clean", &result.clean) ||
      !GetOptionalBool(message, "truncated", &result.truncated)) {
    return common::Result<WorkspaceGitStatusResult>::Failure(
        "git status flags must be booleans");
  }
  const boost::json::value* entries_value = message.if_contains("entries");
  if (entries_value == nullptr || !entries_value->is_array()) {
    return common::Result<WorkspaceGitStatusResult>::Failure(
        "entries must be an array");
  }
  for (const boost::json::value& item : entries_value->get_array()) {
    if (!item.is_object()) {
      return common::Result<WorkspaceGitStatusResult>::Failure(
          "git status entry must be an object");
    }
    const boost::json::object& object = item.as_object();
    WorkspaceGitStatusEntry entry;
    auto entry_path = GetStringField(object, "path");
    if (!entry_path.ok() || entry_path.value().empty()) {
      return common::Result<WorkspaceGitStatusResult>::Failure(
          "git status entry path is invalid");
    }
    entry.path = std::move(entry_path).TakeValue();
    auto state = GetStringField(object, "state");
    if (!state.ok() || state.value().empty()) {
      return common::Result<WorkspaceGitStatusResult>::Failure(
          "git status entry state is invalid");
    }
    entry.state = std::move(state).TakeValue();
    auto index_status = GetOptionalStringWithDefault(object, "index_status");
    if (!index_status.ok()) {
      return common::Result<WorkspaceGitStatusResult>::Failure(
          index_status.error());
    }
    entry.index_status = std::move(index_status).TakeValue();
    auto worktree_status =
        GetOptionalStringWithDefault(object, "worktree_status");
    if (!worktree_status.ok()) {
      return common::Result<WorkspaceGitStatusResult>::Failure(
          worktree_status.error());
    }
    entry.worktree_status = std::move(worktree_status).TakeValue();
    auto original_path = GetOptionalStringWithDefault(object, "original_path");
    if (!original_path.ok()) {
      return common::Result<WorkspaceGitStatusResult>::Failure(
          original_path.error());
    }
    entry.original_path = std::move(original_path).TakeValue();
    if (!GetOptionalBool(object, "untracked", &entry.untracked)) {
      return common::Result<WorkspaceGitStatusResult>::Failure(
          "git status entry untracked must be a boolean");
    }
    result.entries.push_back(std::move(entry));
  }
  return common::Result<WorkspaceGitStatusResult>::Success(
      std::move(result));
}

std::string BuildWorkspaceGitDiff(const WorkspaceGitDiffRequest& request,
                                  std::string_view correlation_id) {
  return BuildWorkspaceTargetFrame(message_type::kWorkspaceGitDiff,
                                   request.workspace_id,
                                   request.workspace_kind, request.repo,
                                   request.path, correlation_id);
}

common::Result<WorkspaceGitDiffRequest> ParseWorkspaceGitDiff(
    const boost::json::object& message) {
  auto target = ParseWorkspaceTarget(message);
  if (!target.ok()) {
    return common::Result<WorkspaceGitDiffRequest>::Failure(target.error());
  }
  auto path = ParseWorkspaceOptionalPath(message);
  if (!path.ok()) {
    return common::Result<WorkspaceGitDiffRequest>::Failure(path.error());
  }
  WorkspaceGitDiffRequest request;
  request.workspace_id = target.value().workspace_id;
  request.workspace_kind = std::move(target.value().workspace_kind);
  request.repo = std::move(target.value().repo);
  request.path = std::move(path).TakeValue();
  return common::Result<WorkspaceGitDiffRequest>::Success(
      std::move(request));
}

std::string BuildWorkspaceGitDiffResult(
    const WorkspaceGitDiffResult& result,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kWorkspaceGitDiffResult;
  object["ok"] = result.ok;
  object["workspace_id"] = result.workspace_id;
  if (!result.ok) {
    object["code"] = result.code;
    object["message"] = result.message;
  } else {
    object["path"] = result.path;
    object["diff"] = result.diff;
    object["truncated"] = result.truncated;
    object["has_changes"] = result.has_changes;
    object["max_bytes"] = result.max_bytes;
    boost::json::array untracked;
    for (const std::string& path : result.untracked) {
      untracked.push_back(boost::json::value(path));
    }
    object["untracked"] = std::move(untracked);
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<WorkspaceGitDiffResult> ParseWorkspaceGitDiffResult(
    const boost::json::object& message) {
  WorkspaceGitDiffResult result;
  auto ok = GetWorkspaceResultStatus(message, &result.workspace_id,
                                     &result.code, &result.message);
  if (!ok.ok()) {
    return common::Result<WorkspaceGitDiffResult>::Failure(ok.error());
  }
  result.ok = ok.value();
  if (!result.ok) {
    return common::Result<WorkspaceGitDiffResult>::Success(
        std::move(result));
  }
  auto path = GetOptionalStringWithDefault(message, "path");
  if (!path.ok()) {
    return common::Result<WorkspaceGitDiffResult>::Failure(path.error());
  }
  result.path = std::move(path).TakeValue();
  auto diff = GetOptionalStringWithDefault(message, "diff");
  if (!diff.ok()) {
    return common::Result<WorkspaceGitDiffResult>::Failure(diff.error());
  }
  result.diff = std::move(diff).TakeValue();
  if (!GetOptionalBool(message, "truncated", &result.truncated) ||
      !GetOptionalBool(message, "has_changes", &result.has_changes)) {
    return common::Result<WorkspaceGitDiffResult>::Failure(
        "git diff flags must be booleans");
  }
  if (!GetOptionalInt64(message, "max_bytes", &result.max_bytes) ||
      result.max_bytes < 0) {
    return common::Result<WorkspaceGitDiffResult>::Failure(
        "invalid max_bytes in workspace_git_diff_result");
  }
  const boost::json::value* untracked_value = message.if_contains("untracked");
  if (untracked_value == nullptr || !untracked_value->is_array()) {
    return common::Result<WorkspaceGitDiffResult>::Failure(
        "untracked must be an array");
  }
  for (const boost::json::value& item : untracked_value->get_array()) {
    if (!item.is_string()) {
      return common::Result<WorkspaceGitDiffResult>::Failure(
          "untracked entries must be strings");
    }
    result.untracked.emplace_back(item.as_string());
  }
  return common::Result<WorkspaceGitDiffResult>::Success(
      std::move(result));
}

std::string BuildWorkspaceRemove(const WorkspaceRemoveRequest& request,
                                 std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kWorkspaceRemove;
  object["workspace_id"] = request.workspace_id;
  object["workspace_kind"] = request.workspace_kind;
  if (!request.repo.empty()) {
    object["repo"] = request.repo;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<WorkspaceRemoveRequest> ParseWorkspaceRemove(
    const boost::json::object& message) {
  auto target = ParseWorkspaceTarget(message);
  if (!target.ok()) {
    return common::Result<WorkspaceRemoveRequest>::Failure(target.error());
  }
  WorkspaceRemoveRequest request;
  request.workspace_id = target.value().workspace_id;
  request.workspace_kind = std::move(target.value().workspace_kind);
  request.repo = std::move(target.value().repo);
  return common::Result<WorkspaceRemoveRequest>::Success(
      std::move(request));
}

std::string BuildWorkspaceRemoved(const WorkspaceRemoveResult& result,
                                  std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kWorkspaceRemoved;
  object["ok"] = result.ok;
  object["workspace_id"] = result.workspace_id;
  object["workspace_kind"] = result.workspace_kind;
  if (!result.ok) {
    object["code"] = result.code;
    object["message"] = result.message;
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<WorkspaceRemoveResult> ParseWorkspaceRemoved(
    const boost::json::object& message) {
  WorkspaceRemoveResult result;
  auto ok = GetWorkspaceResultStatus(message, &result.workspace_id,
                                     &result.code, &result.message);
  if (!ok.ok()) {
    return common::Result<WorkspaceRemoveResult>::Failure(ok.error());
  }
  result.ok = ok.value();
  auto kind = GetOptionalStringWithDefault(message, "workspace_kind");
  if (!kind.ok()) {
    return common::Result<WorkspaceRemoveResult>::Failure(kind.error());
  }
  result.workspace_kind = std::move(kind).TakeValue();
  return common::Result<WorkspaceRemoveResult>::Success(std::move(result));
}

namespace {

common::Result<int> ParseHistoryLimit(const boost::json::object& message,
                                      std::string_view key, int default_limit,
                                      int max_limit) {
  std::int64_t limit = default_limit;
  if (!GetOptionalInt64(message, key, &limit) || limit < 1 ||
      limit > max_limit) {
    return common::Result<int>::Failure(std::string(key) +
                                        " is invalid");
  }
  return common::Result<int>::Success(static_cast<int>(limit));
}

common::Result<std::string> GetBoundedStringField(
    const boost::json::object& object, std::string_view key,
    std::size_t max_bytes, bool allow_empty) {
  auto value = GetOptionalStringWithDefault(object, key);
  if (!value.ok()) {
    return value;
  }
  if ((!allow_empty && value.value().empty()) ||
      value.value().size() > max_bytes) {
    return common::Result<std::string>::Failure(
        "invalid string field: " + std::string(key));
  }
  return value;
}

}  // namespace

std::string BuildPiWebHistoryList(const PiWebHistoryListRequest& request,
                                  std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kPiWebHistoryList;
  object["offset"] = request.offset;
  object["limit"] = request.limit;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<PiWebHistoryListRequest> ParsePiWebHistoryList(
    const boost::json::object& message) {
  PiWebHistoryListRequest request;
  std::int64_t offset = 0;
  if (!GetOptionalInt64(message, "offset", &offset) || offset < 0 ||
      offset > std::numeric_limits<int>::max()) {
    return common::Result<PiWebHistoryListRequest>::Failure(
        "offset is invalid");
  }
  auto limit = ParseHistoryLimit(message, "limit",
                                 kDefaultPiWebHistoryListLimit,
                                 kMaxPiWebHistoryListLimit);
  if (!limit.ok()) {
    return common::Result<PiWebHistoryListRequest>::Failure(limit.error());
  }
  request.offset = static_cast<int>(offset);
  request.limit = limit.value();
  return common::Result<PiWebHistoryListRequest>::Success(
      std::move(request));
}

std::string BuildPiWebHistoryListed(const PiWebHistoryListResult& result,
                                    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kPiWebHistoryListed;
  object["ok"] = result.ok;
  object["offset"] = result.offset;
  object["limit"] = result.limit;
  object["total"] = result.total;
  object["has_more"] = result.has_more;
  if (!result.ok) {
    object["code"] = result.code;
    object["message"] = result.message;
  } else {
    boost::json::array sessions;
    for (const PiWebHistorySession& session : result.sessions) {
      boost::json::object session_object;
      session_object["session_id"] = session.session_id;
      session_object["title"] = session.title;
      session_object["preview"] = session.preview;
      session_object["working_dir"] = session.working_dir;
      session_object["message_count"] = session.message_count;
      session_object["created_at_ms"] = session.created_at_ms;
      session_object["modified_at_ms"] = session.modified_at_ms;
      sessions.push_back(std::move(session_object));
    }
    object["sessions"] = std::move(sessions);
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<PiWebHistoryListResult> ParsePiWebHistoryListed(
    const boost::json::object& message) {
  PiWebHistoryListResult result;
  auto ok = GetBoolField(message, "ok");
  if (!ok.ok()) {
    return common::Result<PiWebHistoryListResult>::Failure(ok.error());
  }
  result.ok = ok.value();
  std::int64_t offset = 0;
  if (!GetOptionalInt64(message, "offset", &offset) || offset < 0 ||
      offset > std::numeric_limits<int>::max()) {
    return common::Result<PiWebHistoryListResult>::Failure(
        "invalid offset in pi_web_history_listed");
  }
  result.offset = static_cast<int>(offset);
  auto limit = ParseHistoryLimit(message, "limit",
                                 kDefaultPiWebHistoryListLimit,
                                 kMaxPiWebHistoryListLimit);
  if (!limit.ok()) {
    return common::Result<PiWebHistoryListResult>::Failure(limit.error());
  }
  result.limit = limit.value();
  if (!GetOptionalInt64(message, "total", &result.total) ||
      result.total < 0) {
    return common::Result<PiWebHistoryListResult>::Failure(
        "invalid total in pi_web_history_listed");
  }
  if (!GetOptionalBool(message, "has_more", &result.has_more)) {
    return common::Result<PiWebHistoryListResult>::Failure(
        "has_more must be a boolean");
  }
  auto code = GetOptionalStringWithDefault(message, "code");
  if (!code.ok()) {
    return common::Result<PiWebHistoryListResult>::Failure(code.error());
  }
  result.code = std::move(code).TakeValue();
  auto error_message = GetOptionalStringWithDefault(message, "message");
  if (!error_message.ok()) {
    return common::Result<PiWebHistoryListResult>::Failure(
        error_message.error());
  }
  result.message = std::move(error_message).TakeValue();
  if (!result.ok) {
    if (result.code.empty()) {
      return common::Result<PiWebHistoryListResult>::Failure(
          "failed history list result requires code");
    }
    return common::Result<PiWebHistoryListResult>::Success(
        std::move(result));
  }
  const boost::json::value* sessions_value = message.if_contains("sessions");
  if (sessions_value == nullptr || !sessions_value->is_array()) {
    return common::Result<PiWebHistoryListResult>::Failure(
        "sessions must be an array");
  }
  for (const boost::json::value& item : sessions_value->get_array()) {
    if (!item.is_object()) {
      return common::Result<PiWebHistoryListResult>::Failure(
          "history session must be an object");
    }
    const boost::json::object& object = item.as_object();
    PiWebHistorySession session;
    auto session_id = GetStringField(object, "session_id");
    if (!session_id.ok() || session_id.value().empty() ||
        session_id.value().size() > 256) {
      return common::Result<PiWebHistoryListResult>::Failure(
          "invalid history session id");
    }
    session.session_id = std::move(session_id).TakeValue();
    auto title = GetBoundedStringField(object, "title", 1024, true);
    if (!title.ok()) {
      return common::Result<PiWebHistoryListResult>::Failure(title.error());
    }
    session.title = std::move(title).TakeValue();
    auto preview = GetBoundedStringField(object, "preview", 4096, true);
    if (!preview.ok()) {
      return common::Result<PiWebHistoryListResult>::Failure(preview.error());
    }
    session.preview = std::move(preview).TakeValue();
    auto working_dir =
        GetBoundedStringField(object, "working_dir", 4096, true);
    if (!working_dir.ok()) {
      return common::Result<PiWebHistoryListResult>::Failure(
          working_dir.error());
    }
    session.working_dir = std::move(working_dir).TakeValue();
    if (!GetOptionalInt64(object, "message_count", &session.message_count) ||
        session.message_count < 0) {
      return common::Result<PiWebHistoryListResult>::Failure(
          "invalid history session message_count");
    }
    if (!GetOptionalInt64(object, "created_at_ms", &session.created_at_ms) ||
        session.created_at_ms < 0 ||
        !GetOptionalInt64(object, "modified_at_ms",
                           &session.modified_at_ms) ||
        session.modified_at_ms < 0) {
      return common::Result<PiWebHistoryListResult>::Failure(
          "invalid history session timestamp");
    }
    result.sessions.push_back(std::move(session));
  }
  if (result.sessions.size() > static_cast<std::size_t>(result.limit)) {
    return common::Result<PiWebHistoryListResult>::Failure(
        "history session page exceeds limit");
  }
  return common::Result<PiWebHistoryListResult>::Success(std::move(result));
}

std::string BuildPiWebHistoryRead(const PiWebHistoryReadRequest& request,
                                  std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kPiWebHistoryRead;
  object["session_id"] = request.session_id;
  object["before_offset"] = request.before_offset;
  object["limit"] = request.limit;
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<PiWebHistoryReadRequest> ParsePiWebHistoryRead(
    const boost::json::object& message) {
  PiWebHistoryReadRequest request;
  auto session_id = GetStringField(message, "session_id");
  if (!session_id.ok() || session_id.value().empty() ||
      session_id.value().size() > 128 ||
      !IsValidResourceName(session_id.value())) {
    return common::Result<PiWebHistoryReadRequest>::Failure(
        "invalid history session_id");
  }
  request.session_id = std::move(session_id).TakeValue();
  if (!GetOptionalInt64(message, "before_offset", &request.before_offset) ||
      request.before_offset < 0) {
    return common::Result<PiWebHistoryReadRequest>::Failure(
        "before_offset is invalid");
  }
  auto limit = ParseHistoryLimit(message, "limit",
                                 kDefaultPiWebHistoryMessageLimit,
                                 kMaxPiWebHistoryMessageLimit);
  if (!limit.ok()) {
    return common::Result<PiWebHistoryReadRequest>::Failure(limit.error());
  }
  request.limit = limit.value();
  return common::Result<PiWebHistoryReadRequest>::Success(
      std::move(request));
}

std::string BuildPiWebHistoryReadResult(
    const PiWebHistoryReadResult& result,
    std::string_view correlation_id) {
  boost::json::object object;
  object["type"] = message_type::kPiWebHistoryReadResult;
  object["ok"] = result.ok;
  if (!result.ok) {
    object["code"] = result.code;
    object["message"] = result.message;
    if (!result.session_id.empty()) {
      object["session_id"] = result.session_id;
    }
  } else {
    object["session_id"] = result.session_id;
    object["title"] = result.title;
    object["working_dir"] = result.working_dir;
    object["message_count"] = result.message_count;
    object["next_before_offset"] = result.next_before_offset;
    object["has_more"] = result.has_more;
    boost::json::array messages;
    for (const PiWebHistoryMessage& message_item : result.messages) {
      boost::json::object message_object;
      message_object["message_id"] = message_item.message_id;
      message_object["role"] = message_item.role;
      message_object["text"] = message_item.text;
      if (!message_item.thinking.empty()) {
        message_object["thinking"] = message_item.thinking;
      }
      if (!message_item.tool_name.empty()) {
        message_object["tool_name"] = message_item.tool_name;
      }
      if (!message_item.tool_call_id.empty()) {
        message_object["tool_call_id"] = message_item.tool_call_id;
      }
      if (message_item.is_error) {
        message_object["is_error"] = true;
      }
      if (message_item.truncated) {
        message_object["truncated"] = true;
      }
      message_object["timestamp_ms"] = message_item.timestamp_ms;
      messages.push_back(std::move(message_object));
    }
    object["messages"] = std::move(messages);
  }
  SetCorrelationId(&object, correlation_id);
  return SerializeJson(object);
}

common::Result<PiWebHistoryReadResult> ParsePiWebHistoryReadResult(
    const boost::json::object& message) {
  PiWebHistoryReadResult result;
  auto ok = GetBoolField(message, "ok");
  if (!ok.ok()) {
    return common::Result<PiWebHistoryReadResult>::Failure(ok.error());
  }
  result.ok = ok.value();
  auto session_id = GetOptionalStringWithDefault(message, "session_id");
  if (!session_id.ok()) {
    return common::Result<PiWebHistoryReadResult>::Failure(
        session_id.error());
  }
  result.session_id = std::move(session_id).TakeValue();
  auto code = GetOptionalStringWithDefault(message, "code");
  if (!code.ok()) {
    return common::Result<PiWebHistoryReadResult>::Failure(code.error());
  }
  result.code = std::move(code).TakeValue();
  auto error_message = GetOptionalStringWithDefault(message, "message");
  if (!error_message.ok()) {
    return common::Result<PiWebHistoryReadResult>::Failure(
        error_message.error());
  }
  result.message = std::move(error_message).TakeValue();
  if (!result.ok) {
    if (result.code.empty()) {
      return common::Result<PiWebHistoryReadResult>::Failure(
          "failed history read result requires code");
    }
    return common::Result<PiWebHistoryReadResult>::Success(
        std::move(result));
  }
  if (result.session_id.empty()) {
    return common::Result<PiWebHistoryReadResult>::Failure(
        "history read result requires session_id");
  }
  auto title = GetBoundedStringField(message, "title", 1024, true);
  if (!title.ok()) {
    return common::Result<PiWebHistoryReadResult>::Failure(title.error());
  }
  result.title = std::move(title).TakeValue();
  auto working_dir =
      GetBoundedStringField(message, "working_dir", 4096, true);
  if (!working_dir.ok()) {
    return common::Result<PiWebHistoryReadResult>::Failure(
        working_dir.error());
  }
  result.working_dir = std::move(working_dir).TakeValue();
  if (!GetOptionalInt64(message, "message_count", &result.message_count) ||
      result.message_count < 0 ||
      !GetOptionalInt64(message, "next_before_offset",
                        &result.next_before_offset) ||
      result.next_before_offset < 0 ||
      !GetOptionalBool(message, "has_more", &result.has_more)) {
    return common::Result<PiWebHistoryReadResult>::Failure(
        "invalid history read result metadata");
  }
  const boost::json::value* messages_value = message.if_contains("messages");
  if (messages_value == nullptr || !messages_value->is_array()) {
    return common::Result<PiWebHistoryReadResult>::Failure(
        "messages must be an array");
  }
  for (const boost::json::value& item : messages_value->get_array()) {
    if (!item.is_object()) {
      return common::Result<PiWebHistoryReadResult>::Failure(
          "history message must be an object");
    }
    const boost::json::object& object = item.as_object();
    PiWebHistoryMessage message_item;
    auto message_id =
        GetBoundedStringField(object, "message_id", 256, true);
    if (!message_id.ok()) {
      return common::Result<PiWebHistoryReadResult>::Failure(
          message_id.error());
    }
    message_item.message_id = std::move(message_id).TakeValue();
    auto role = GetStringField(object, "role");
    if (!role.ok() || role.value().empty() || role.value().size() > 64) {
      return common::Result<PiWebHistoryReadResult>::Failure(
          "invalid history message role");
    }
    message_item.role = std::move(role).TakeValue();
    auto text = GetBoundedStringField(object, "text",
                                      kMaxPiWebHistoryTextBytes, true);
    if (!text.ok()) {
      return common::Result<PiWebHistoryReadResult>::Failure(text.error());
    }
    message_item.text = std::move(text).TakeValue();
    auto thinking = GetBoundedStringField(
        object, "thinking", kMaxPiWebHistoryThinkingBytes, true);
    if (!thinking.ok()) {
      return common::Result<PiWebHistoryReadResult>::Failure(
          thinking.error());
    }
    message_item.thinking = std::move(thinking).TakeValue();
    auto tool_name =
        GetBoundedStringField(object, "tool_name", 256, true);
    if (!tool_name.ok()) {
      return common::Result<PiWebHistoryReadResult>::Failure(
          tool_name.error());
    }
    message_item.tool_name = std::move(tool_name).TakeValue();
    auto tool_call_id =
        GetBoundedStringField(object, "tool_call_id", 256, true);
    if (!tool_call_id.ok()) {
      return common::Result<PiWebHistoryReadResult>::Failure(
          tool_call_id.error());
    }
    message_item.tool_call_id = std::move(tool_call_id).TakeValue();
    if (!GetOptionalBool(object, "is_error", &message_item.is_error) ||
        !GetOptionalBool(object, "truncated", &message_item.truncated)) {
      return common::Result<PiWebHistoryReadResult>::Failure(
          "history message flags must be booleans");
    }
    if (!GetOptionalInt64(object, "timestamp_ms",
                          &message_item.timestamp_ms) ||
        message_item.timestamp_ms < 0) {
      return common::Result<PiWebHistoryReadResult>::Failure(
          "invalid history message timestamp");
    }
    result.messages.push_back(std::move(message_item));
  }
  if (result.messages.size() >
      static_cast<std::size_t>(kMaxPiWebHistoryMessageLimit)) {
    return common::Result<PiWebHistoryReadResult>::Failure(
        "history message page exceeds limit");
  }
  return common::Result<PiWebHistoryReadResult>::Success(
      std::move(result));
}

std::string BuildManagedSessionNotification(std::string_view session_id) {
  boost::json::object object;
  object["type"] = message_type::kManagedSessionNotification;
  object["session_id"] = session_id;
  return SerializeJson(object);
}

std::string BuildSessionItemNotification(std::string_view session_id,
                                         const SessionItem& item) {
  boost::json::object object;
  object["type"] = message_type::kSessionItemNotification;
  object["session_id"] = session_id;
  object["item"] = SessionItemToJson(item);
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
