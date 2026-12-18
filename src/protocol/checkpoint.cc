#include "protocol/checkpoint.h"

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/json.hpp>

#include "protocol/messages.h"

namespace agent_hub::protocol {
namespace {

namespace json = boost::json;

constexpr char kDefaultDroppedNote[] =
    "hidden reasoning, prompt caches, and tool-session state are not carried";

struct CheckpointAccumulator {
  std::string system_prompt;
  std::set<std::string> dropped;
  json::array messages;
  std::vector<std::string> files;
};

bool IsAllowedField(std::string_view key,
                    std::initializer_list<std::string_view> allowed) {
  for (std::string_view candidate : allowed) {
    if (candidate == key) {
      return true;
    }
  }
  return false;
}

void CollectUnknownFields(const json::object& object,
                          std::initializer_list<std::string_view> allowed,
                          CheckpointAccumulator* acc) {
  for (const auto& [key, value] : object) {
    (void)value;
    std::string name(key);
    if (!IsAllowedField(name, allowed)) {
      acc->dropped.insert(std::move(name));
    }
  }
}

void AppendUniqueFile(const std::string& value, CheckpointAccumulator* acc) {
  if (value.empty()) {
    return;
  }
  if (std::find(acc->files.begin(), acc->files.end(), value) ==
      acc->files.end()) {
    acc->files.push_back(value);
  }
}

void AppendFilesFromArray(const json::value* value,
                          CheckpointAccumulator* acc) {
  if (value == nullptr) {
    return;
  }
  if (!value->is_array()) {
    acc->dropped.insert("files");
    return;
  }
  for (const json::value& item : value->get_array()) {
    if (!item.is_string()) {
      acc->dropped.insert("files");
      continue;
    }
    AppendUniqueFile(std::string(item.as_string()), acc);
  }
}

void AppendFilesFromPayload(const json::object& payload,
                            CheckpointAccumulator* acc) {
  AppendFilesFromArray(payload.if_contains("files"), acc);
}

void AppendMessage(CheckpointAccumulator* acc, std::string role,
                   std::string content, json::array tool_calls = {}) {
  if (role.empty()) {
    return;
  }
  json::object message;
  message["role"] = std::move(role);
  message["content"] = std::move(content);
  if (!tool_calls.empty()) {
    message["tool_calls"] = std::move(tool_calls);
  }
  acc->messages.push_back(std::move(message));
}

void AppendToolCalls(const json::value* value, json::array* out,
                     CheckpointAccumulator* acc) {
  if (value == nullptr) {
    return;
  }
  if (!value->is_array()) {
    acc->dropped.insert("tool_calls");
    return;
  }
  for (const json::value& item : value->get_array()) {
    if (!item.is_object()) {
      acc->dropped.insert("tool_calls");
      continue;
    }
    const json::object& object = item.as_object();
    CollectUnknownFields(object, {"name", "summary"}, acc);
    const json::value* name_value = object.if_contains("name");
    if (name_value == nullptr || !name_value->is_string() ||
        name_value->as_string().empty()) {
      acc->dropped.insert("name");
      continue;
    }
    std::string summary;
    const json::value* summary_value = object.if_contains("summary");
    if (summary_value != nullptr) {
      if (summary_value->is_string()) {
        summary = std::string(summary_value->as_string());
      } else {
        acc->dropped.insert("summary");
      }
    }
    json::object call;
    call["name"] = std::string(name_value->as_string());
    call["summary"] = std::move(summary);
    out->push_back(std::move(call));
  }
}

bool AppendNeutralMessage(const json::value& value,
                          CheckpointAccumulator* acc) {
  if (!value.is_object()) {
    return false;
  }
  const json::object& object = value.as_object();
  CollectUnknownFields(object, {"role", "content", "tool_calls"}, acc);
  const json::value* role_value = object.if_contains("role");
  const json::value* content_value = object.if_contains("content");
  if (role_value == nullptr || !role_value->is_string() ||
      role_value->as_string().empty()) {
    acc->dropped.insert("role");
    return false;
  }
  if (content_value == nullptr || !content_value->is_string()) {
    acc->dropped.insert("content");
    return false;
  }
  json::array tool_calls;
  AppendToolCalls(object.if_contains("tool_calls"), &tool_calls, acc);
  AppendMessage(acc, std::string(role_value->as_string()),
                std::string(content_value->as_string()),
                std::move(tool_calls));
  return true;
}

void AppendImportedCheckpoint(const json::object& payload,
                              CheckpointAccumulator* acc) {
  const json::value* checkpoint_value = payload.if_contains("checkpoint");
  if (checkpoint_value == nullptr || !checkpoint_value->is_object()) {
    acc->dropped.insert("checkpoint");
    return;
  }
  const json::object& checkpoint = checkpoint_value->as_object();
  if (acc->system_prompt.empty()) {
    const json::value* prompt = checkpoint.if_contains("system_prompt");
    if (prompt != nullptr) {
      if (prompt->is_string()) {
        acc->system_prompt = std::string(prompt->as_string());
      } else {
        acc->dropped.insert("system_prompt");
      }
    }
  }
  const json::value* imported_messages = checkpoint.if_contains("messages");
  if (imported_messages != nullptr) {
    if (!imported_messages->is_array()) {
      acc->dropped.insert("messages");
    } else {
      for (const json::value& item : imported_messages->get_array()) {
        if (!AppendNeutralMessage(item, acc)) {
          acc->dropped.insert("messages");
        }
      }
    }
  }
  const json::value* imported_files = checkpoint.if_contains("files_touched");
  if (imported_files != nullptr) {
    if (!imported_files->is_array()) {
      acc->dropped.insert("files_touched");
    } else {
      for (const json::value& item : imported_files->get_array()) {
        if (!item.is_string()) {
          acc->dropped.insert("files_touched");
          continue;
        }
        AppendUniqueFile(std::string(item.as_string()), acc);
      }
    }
  }
}

void AppendEvent(const CheckpointEvent& event, CheckpointAccumulator* acc) {
  if (!event.payload.is_object()) {
    return;
  }
  const json::object& payload = event.payload.as_object();
  if (event.event_type == "message") {
    CollectUnknownFields(payload, {"role", "content", "tool_calls", "files"},
                         acc);
    const json::value* role = payload.if_contains("role");
    const json::value* content = payload.if_contains("content");
    bool valid = true;
    if (role == nullptr || !role->is_string() ||
        role->as_string().empty()) {
      acc->dropped.insert("role");
      valid = false;
    }
    if (content == nullptr || !content->is_string()) {
      acc->dropped.insert("content");
      valid = false;
    }
    if (!valid) {
      return;
    }
    json::array tool_calls;
    AppendToolCalls(payload.if_contains("tool_calls"), &tool_calls, acc);
    AppendMessage(acc, std::string(role->as_string()),
                  std::string(content->as_string()), std::move(tool_calls));
    AppendFilesFromPayload(payload, acc);
    return;
  }
  if (event.event_type == "tool_call") {
    CollectUnknownFields(
        payload, {"tool", "name", "tool_name", "summary", "arguments", "files"},
        acc);
    std::string tool_name;
    bool found_tool = false;
    for (std::string_view key : {"tool", "name", "tool_name"}) {
      const json::value* value = payload.if_contains(key);
      if (value == nullptr) {
        continue;
      }
      if (!value->is_string()) {
        acc->dropped.insert(std::string(key));
        continue;
      }
      if (!value->as_string().empty()) {
        tool_name = std::string(value->as_string());
        found_tool = true;
        break;
      }
    }
    if (!found_tool) {
      acc->dropped.insert("tool");
      return;
    }
    std::string summary;
    const json::value* summary_value = payload.if_contains("summary");
    if (summary_value != nullptr) {
      if (summary_value->is_string()) {
        summary = std::string(summary_value->as_string());
      } else {
        acc->dropped.insert("summary");
      }
    }
    if (summary.empty()) {
      const json::value* arguments = payload.if_contains("arguments");
      if (arguments != nullptr && !arguments->is_null()) {
        if (arguments->is_string()) {
          summary = std::string(arguments->as_string());
        } else {
          summary = SerializeJson(*arguments);
        }
      }
    }
    json::array calls;
    json::object call;
    call["name"] = std::move(tool_name);
    call["summary"] = std::move(summary);
    calls.push_back(std::move(call));
    AppendMessage(acc, "assistant", "", std::move(calls));
    AppendFilesFromPayload(payload, acc);
    return;
  }
  if (event.event_type == "tool_result" ||
      event.event_type == "tool_output") {
    CollectUnknownFields(
        payload, {"content", "text", "summary", "tool", "name", "files"},
        acc);
    std::string content;
    bool found_content = false;
    for (std::string_view key : {"content", "text", "summary"}) {
      const json::value* value = payload.if_contains(key);
      if (value == nullptr) {
        continue;
      }
      if (!value->is_string()) {
        acc->dropped.insert(std::string(key));
        continue;
      }
      content = std::string(value->as_string());
      found_content = true;
      break;
    }
    if (!found_content) {
      acc->dropped.insert("content");
      return;
    }
    AppendMessage(acc, "tool", std::move(content));
    AppendFilesFromPayload(payload, acc);
    return;
  }
  if (event.event_type == "runtime_output") {
    CollectUnknownFields(payload, {"stream", "text", "files"}, acc);
    const json::value* text = payload.if_contains("text");
    if (text == nullptr) {
      return;
    }
    if (!text->is_string()) {
      acc->dropped.insert("text");
      return;
    }
    std::string content(text->as_string());
    if (!content.empty()) {
      AppendMessage(acc, "tool", std::move(content));
    }
    AppendFilesFromPayload(payload, acc);
    return;
  }
  if (event.event_type == "files_touched") {
    CollectUnknownFields(payload, {"files"}, acc);
    AppendFilesFromPayload(payload, acc);
    return;
  }
  if (event.event_type == "session_imported") {
    CollectUnknownFields(
        payload,
        {"checkpoint", "source_machine", "source_session_id", "checkpoint_id",
         "dropped_fields_note", "task_id"},
        acc);
    AppendImportedCheckpoint(payload, acc);
    return;
  }
}

std::string BuildDroppedNote(const std::set<std::string>& dropped) {
  if (dropped.empty()) {
    return std::string("no runtime-specific fields present; ") +
           kDefaultDroppedNote;
  }
  std::string note = "dropped runtime-specific fields: ";
  bool first = true;
  for (const std::string& field : dropped) {
    if (!first) {
      note += ", ";
    }
    note += field;
    first = false;
  }
  note += "; ";
  note += kDefaultDroppedNote;
  return note;
}

}  // namespace

common::Result<BuiltCheckpoint> BuildNeutralCheckpoint(
    const CheckpointExportRequest& request, std::string_view source_machine) {
  if (request.task_id < 1) {
    return common::Result<BuiltCheckpoint>::Failure(
        "checkpoint task_id must be >= 1");
  }
  if (source_machine.empty()) {
    return common::Result<BuiltCheckpoint>::Failure(
        "checkpoint source machine must not be empty");
  }
  CheckpointAccumulator acc;
  acc.system_prompt = request.system_prompt;
  for (const CheckpointEvent& event : request.events) {
    AppendEvent(event, &acc);
  }
  const std::string dropped_note = BuildDroppedNote(acc.dropped);
  json::array files_array;
  for (const std::string& file : acc.files) {
    files_array.push_back(json::value(std::string_view(file)));
  }
  json::object checkpoint;
  checkpoint["version"] = 1;
  checkpoint["task_id"] = request.task_id;
  checkpoint["source_machine"] = std::string(source_machine);
  if (!acc.system_prompt.empty()) {
    checkpoint["system_prompt"] = std::move(acc.system_prompt);
  }
  checkpoint["messages"] = std::move(acc.messages);
  checkpoint["files_touched"] = std::move(files_array);
  checkpoint["dropped_fields_note"] = dropped_note;

  BuiltCheckpoint built;
  built.checkpoint = std::move(checkpoint);
  built.dropped_fields_note = dropped_note;
  return common::Result<BuiltCheckpoint>::Success(std::move(built));
}

common::Result<ValidatedCheckpoint> ValidateNeutralCheckpoint(
    const json::object& checkpoint) {
  auto version = GetInt64Field(checkpoint, "version");
  if (!version.ok()) {
    return common::Result<ValidatedCheckpoint>::Failure(version.error());
  }
  if (version.value() != 1) {
    return common::Result<ValidatedCheckpoint>::Failure(
        "unsupported checkpoint version");
  }
  auto task_id = GetInt64Field(checkpoint, "task_id");
  if (!task_id.ok()) {
    return common::Result<ValidatedCheckpoint>::Failure(task_id.error());
  }
  if (task_id.value() < 1) {
    return common::Result<ValidatedCheckpoint>::Failure(
        "checkpoint task_id must be >= 1");
  }
  auto source_machine = GetStringField(checkpoint, "source_machine");
  if (!source_machine.ok()) {
    return common::Result<ValidatedCheckpoint>::Failure(
        source_machine.error());
  }
  if (source_machine.value().empty()) {
    return common::Result<ValidatedCheckpoint>::Failure(
        "checkpoint source_machine must not be empty");
  }
  const json::value* system_prompt = checkpoint.if_contains("system_prompt");
  if (system_prompt != nullptr && !system_prompt->is_string()) {
    return common::Result<ValidatedCheckpoint>::Failure(
        "checkpoint system_prompt must be a string");
  }
  const json::value* messages = checkpoint.if_contains("messages");
  if (messages == nullptr || !messages->is_array()) {
    return common::Result<ValidatedCheckpoint>::Failure(
        "checkpoint messages must be an array");
  }
  for (const json::value& item : messages->get_array()) {
    if (!item.is_object()) {
      return common::Result<ValidatedCheckpoint>::Failure(
          "checkpoint message must be an object");
    }
    const json::object& message = item.as_object();
    auto role = GetStringField(message, "role");
    if (!role.ok() || role.value().empty()) {
      return common::Result<ValidatedCheckpoint>::Failure(
          "checkpoint message requires a non-empty role");
    }
    auto content = GetStringField(message, "content");
    if (!content.ok()) {
      return common::Result<ValidatedCheckpoint>::Failure(content.error());
    }
    const json::value* tool_calls = message.if_contains("tool_calls");
    if (tool_calls != nullptr) {
      if (!tool_calls->is_array()) {
        return common::Result<ValidatedCheckpoint>::Failure(
            "checkpoint message tool_calls must be an array");
      }
      for (const json::value& call : tool_calls->get_array()) {
        if (!call.is_object()) {
          return common::Result<ValidatedCheckpoint>::Failure(
              "checkpoint tool call must be an object");
        }
        const json::object& call_object = call.as_object();
        auto name = GetStringField(call_object, "name");
        if (!name.ok() || name.value().empty()) {
          return common::Result<ValidatedCheckpoint>::Failure(
              "checkpoint tool call requires a non-empty name");
        }
        auto summary = GetStringField(call_object, "summary");
        if (!summary.ok()) {
          return common::Result<ValidatedCheckpoint>::Failure(
              summary.error());
        }
      }
    }
  }
  const json::value* files = checkpoint.if_contains("files_touched");
  if (files == nullptr || !files->is_array()) {
    return common::Result<ValidatedCheckpoint>::Failure(
        "checkpoint files_touched must be an array");
  }
  for (const json::value& item : files->get_array()) {
    if (!item.is_string()) {
      return common::Result<ValidatedCheckpoint>::Failure(
          "checkpoint files_touched entries must be strings");
    }
  }
  auto note = GetStringField(checkpoint, "dropped_fields_note");
  if (!note.ok()) {
    return common::Result<ValidatedCheckpoint>::Failure(note.error());
  }
  if (note.value().empty()) {
    return common::Result<ValidatedCheckpoint>::Failure(
        "checkpoint dropped_fields_note must not be empty");
  }
  ValidatedCheckpoint validated;
  validated.task_id = task_id.value();
  validated.source_machine = std::move(source_machine).TakeValue();
  validated.dropped_fields_note = std::move(note).TakeValue();
  return common::Result<ValidatedCheckpoint>::Success(
      std::move(validated));
}

}  // namespace agent_hub::protocol
