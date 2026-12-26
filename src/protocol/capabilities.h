#ifndef AGENT_HUB_SRC_PROTOCOL_CAPABILITIES_H_
#define AGENT_HUB_SRC_PROTOCOL_CAPABILITIES_H_

#include <optional>
#include <string>
#include <string_view>

#include <boost/json/object.hpp>

#include "common/result.h"

namespace agent_hub::protocol {

// Adapter ids classify how a runtime or task is integrated with the hub.
// The values are opaque strings on the wire; unknown adapters are treated as
// read-only event sources unless they explicitly advertise capabilities.
inline constexpr std::string_view kAdapterAcpManaged = "acp-managed";
inline constexpr std::string_view kAdapterCliLaunch = "cli-launch";
inline constexpr std::string_view kAdapterExternalAttach =
    "external-attach";
inline constexpr std::string_view kAdapterHubInternal = "hub-internal";
inline constexpr std::string_view kCapabilityNotSupported =
    "capability_not_supported";

// Session capabilities describe which operator actions and views a session
// adapter supports. They are serialized on managed and observed session JSON.
struct SessionCapabilities {
  bool view_events = false;
  bool can_prompt = false;
  bool can_cancel = false;
  bool can_close = false;
  bool streaming_items = false;
  bool permission_gates = false;
  bool workspace_files = false;
  bool workspace_git = false;
  bool workspace_remove = false;
  bool inbox_messages = false;
  bool resume_history = false;
};

// Task capabilities describe which task actions and linked session views are
// available. They are serialized on task JSON records.
struct TaskCapabilities {
  bool can_cancel = false;
  bool can_prompt = false;
  bool attach_code = false;
  bool can_create_pr = false;
  bool can_refresh_pr = false;
  bool can_export_checkpoint = false;
  bool can_open_session = false;
  bool workspace_files = false;
  bool workspace_git = false;
  bool workspace_remove = false;
  bool inbox_messages = false;
};

// Empty adapter ids default to ACP managed for backward compatibility with
// workers and persisted records created before adapter metadata existed.
std::string EffectiveAdapter(std::string_view adapter);

// Returns the default capability set for an adapter. Unknown adapters only
// expose read-only event telemetry.
SessionCapabilities DefaultSessionCapabilities(std::string_view adapter);

// Uses explicit capabilities when advertised, otherwise the adapter default.
SessionCapabilities EffectiveSessionCapabilities(
    std::string_view adapter,
    const std::optional<SessionCapabilities>& explicit_capabilities);

boost::json::object SessionCapabilitiesToJson(
    const SessionCapabilities& capabilities);
boost::json::object TaskCapabilitiesToJson(
    const TaskCapabilities& capabilities);

// Parses an explicit adapter capability object. Present known fields must be
// booleans; omitted fields default to false and unknown fields are ignored
// for forward compatibility.
common::Result<SessionCapabilities> ParseSessionCapabilities(
    const boost::json::object& object);

}  // namespace agent_hub::protocol

#endif  // AGENT_HUB_SRC_PROTOCOL_CAPABILITIES_H_
