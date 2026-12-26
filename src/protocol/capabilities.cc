#include "protocol/capabilities.h"

#include <string>
#include <string_view>

#include <boost/json/value.hpp>

namespace agent_hub::protocol {
namespace {

common::Result<bool> ReadCapabilityBool(const boost::json::object& object,
                                        std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return common::Result<bool>::Success(false);
  }
  if (!value->is_bool()) {
    return common::Result<bool>::Failure(
        "capability field is not a boolean: " + std::string(key));
  }
  return common::Result<bool>::Success(value->get_bool());
}

}  // namespace

std::string EffectiveAdapter(std::string_view adapter) {
  if (adapter.empty()) {
    return std::string(kAdapterAcpManaged);
  }
  return std::string(adapter);
}

SessionCapabilities DefaultSessionCapabilities(std::string_view adapter) {
  SessionCapabilities capabilities;
  capabilities.view_events = true;
  const std::string effective = EffectiveAdapter(adapter);
  if (effective == kAdapterAcpManaged) {
    capabilities.can_prompt = true;
    capabilities.can_cancel = true;
    capabilities.can_close = true;
    capabilities.streaming_items = true;
    capabilities.permission_gates = true;
    capabilities.workspace_files = true;
    capabilities.workspace_git = true;
    capabilities.workspace_remove = true;
  } else if (effective == kAdapterExternalAttach) {
    capabilities.inbox_messages = true;
  }
  return capabilities;
}

SessionCapabilities EffectiveSessionCapabilities(
    std::string_view adapter,
    const std::optional<SessionCapabilities>& explicit_capabilities) {
  if (explicit_capabilities.has_value()) {
    return *explicit_capabilities;
  }
  return DefaultSessionCapabilities(adapter);
}

boost::json::object SessionCapabilitiesToJson(
    const SessionCapabilities& capabilities) {
  boost::json::object object;
  object["view_events"] = capabilities.view_events;
  object["can_prompt"] = capabilities.can_prompt;
  object["can_cancel"] = capabilities.can_cancel;
  object["can_close"] = capabilities.can_close;
  object["streaming_items"] = capabilities.streaming_items;
  object["permission_gates"] = capabilities.permission_gates;
  object["workspace_files"] = capabilities.workspace_files;
  object["workspace_git"] = capabilities.workspace_git;
  object["workspace_remove"] = capabilities.workspace_remove;
  object["inbox_messages"] = capabilities.inbox_messages;
  object["resume_history"] = capabilities.resume_history;
  return object;
}

boost::json::object TaskCapabilitiesToJson(
    const TaskCapabilities& capabilities) {
  boost::json::object object;
  object["can_cancel"] = capabilities.can_cancel;
  object["can_prompt"] = capabilities.can_prompt;
  object["attach_code"] = capabilities.attach_code;
  object["can_create_pr"] = capabilities.can_create_pr;
  object["can_refresh_pr"] = capabilities.can_refresh_pr;
  object["can_export_checkpoint"] = capabilities.can_export_checkpoint;
  object["can_open_session"] = capabilities.can_open_session;
  object["workspace_files"] = capabilities.workspace_files;
  object["workspace_git"] = capabilities.workspace_git;
  object["workspace_remove"] = capabilities.workspace_remove;
  object["inbox_messages"] = capabilities.inbox_messages;
  return object;
}

common::Result<SessionCapabilities> ParseSessionCapabilities(
    const boost::json::object& object) {
  SessionCapabilities capabilities;
  struct Field {
    std::string_view key;
    bool* target;
  };
  const Field fields[] = {
      {"view_events", &capabilities.view_events},
      {"can_prompt", &capabilities.can_prompt},
      {"can_cancel", &capabilities.can_cancel},
      {"can_close", &capabilities.can_close},
      {"streaming_items", &capabilities.streaming_items},
      {"permission_gates", &capabilities.permission_gates},
      {"workspace_files", &capabilities.workspace_files},
      {"workspace_git", &capabilities.workspace_git},
      {"workspace_remove", &capabilities.workspace_remove},
      {"inbox_messages", &capabilities.inbox_messages},
      {"resume_history", &capabilities.resume_history},
  };
  for (const Field& field : fields) {
    auto value = ReadCapabilityBool(object, field.key);
    if (!value.ok()) {
      return common::Result<SessionCapabilities>::Failure(value.error());
    }
    *field.target = value.value();
  }
  return common::Result<SessionCapabilities>::Success(
      std::move(capabilities));
}

}  // namespace agent_hub::protocol
