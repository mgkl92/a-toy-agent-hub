#include "worker/acp_item_assembler.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>

#include <boost/json/array.hpp>
#include <boost/json/object.hpp>
#include <boost/json/serialize.hpp>

namespace agent_hub::worker {
namespace {

constexpr std::size_t kMaxTextBytes = 200 * 1024;
constexpr std::size_t kPreviewBytes = 64 * 1024;

std::string GetStringOrEmpty(const boost::json::object& object,
                             std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_string()) {
    return {};
  }
  return std::string(value->as_string());
}

std::string ExtractContentText(const boost::json::object& update) {
  const boost::json::value* content = update.if_contains("content");
  if (content == nullptr) {
    return {};
  }
  if (content->is_string()) {
    return std::string(content->as_string());
  }
  if (content->is_object()) {
    const boost::json::object& block = content->as_object();
    const std::string type = GetStringOrEmpty(block, "type");
    if (!type.empty() && type != "text") {
      return {};
    }
    return GetStringOrEmpty(block, "text");
  }
  if (content->is_array()) {
    std::string text;
    for (const boost::json::value& entry : content->get_array()) {
      if (!entry.is_object()) {
        continue;
      }
      const boost::json::object& block = entry.as_object();
      const std::string type = GetStringOrEmpty(block, "type");
      if (!type.empty() && type != "text") {
        continue;
      }
      text += GetStringOrEmpty(block, "text");
    }
    return text;
  }
  return {};
}

boost::json::object CopyFieldsExcept(const boost::json::object& object,
                                     std::string_view skip_key) {
  boost::json::object copy;
  for (const auto& [key, value] : object) {
    if (key == skip_key) {
      continue;
    }
    copy[key] = value;
  }
  return copy;
}

bool IsTerminalToolStatus(std::string_view status) {
  return status == "completed" || status == "failed";
}

}  // namespace

AcpItemAssembler::AcpItemAssembler(std::string session_id,
                                   Callbacks callbacks)
    : session_id_(std::move(session_id)), callbacks_(std::move(callbacks)) {}

protocol::SessionItem AcpItemAssembler::MakeItem(std::string_view turn_id,
                                                 std::string_view kind) {
  protocol::SessionItem item;
  item.item_seq = next_seq_++;
  item.item_id = "item-" + std::to_string(item.item_seq);
  item.turn_id = std::string(turn_id);
  item.kind = std::string(kind);
  return item;
}

void AcpItemAssembler::EmitUpsert(const protocol::SessionItem& item) {
  if (callbacks_.upsert) {
    callbacks_.upsert(item);
  }
}

void AcpItemAssembler::EmitDelta(const protocol::SessionItem& item,
                                 std::string_view delta) {
  if (delta.empty() || !callbacks_.delta) {
    return;
  }
  protocol::SessionDelta frame;
  frame.session_id = session_id_;
  frame.turn_id = item.turn_id;
  frame.item_id = item.item_id;
  frame.item_seq = item.item_seq;
  frame.kind = item.kind;
  frame.delta = std::string(delta);
  callbacks_.delta(frame);
}

void AcpItemAssembler::FitPayload(protocol::SessionItem* item) {
  const std::string serialized =
      boost::json::serialize(boost::json::value(item->payload));
  if (serialized.size() <= protocol::kMaxSessionItemPayloadBytes) {
    return;
  }
  item->truncated = true;
  boost::json::object bounded;
  bounded["truncated"] = true;
  bounded["original_size"] = static_cast<std::int64_t>(serialized.size());
  bounded["preview"] = serialized.substr(
      0, std::min<std::size_t>(serialized.size(), kPreviewBytes));
  item->payload = std::move(bounded);
}

void AcpItemAssembler::FlushChunk(bool completed) {
  if (!active_chunk_item_.has_value()) {
    open_chunk_kind_.clear();
    active_chunk_text_.clear();
    return;
  }
  active_chunk_item_->completed = completed;
  active_chunk_item_->payload["text"] = active_chunk_text_;
  FitPayload(&*active_chunk_item_);
  EmitUpsert(*active_chunk_item_);
  active_chunk_item_.reset();
  open_chunk_kind_.clear();
  active_chunk_text_.clear();
}

void AcpItemAssembler::BeginTurn(std::string_view turn_id,
                                 std::string_view prompt) {
  FlushChunk(true);
  active_turn_id_ = std::string(turn_id);
  protocol::SessionItem item = MakeItem(turn_id, "user_message");
  item.payload["text"] = std::string(prompt);
  item.completed = true;
  FitPayload(&item);
  EmitUpsert(item);
}

void AcpItemAssembler::ApplyUpdate(std::string_view turn_id,
                                   const boost::json::value& update) {
  if (!update.is_object()) {
    return;
  }
  const boost::json::object& object = update.as_object();
  const std::string update_type = GetStringOrEmpty(object, "sessionUpdate");
  if (update_type.empty()) {
    return;
  }
  if (update_type == "agent_message_chunk" ||
      update_type == "agent_thought_chunk" ||
      update_type == "user_message_chunk") {
    const std::string text = ExtractContentText(object);
    std::string chunk_kind;
    if (update_type == "agent_message_chunk") {
      chunk_kind = "agent_message";
    } else if (update_type == "agent_thought_chunk") {
      chunk_kind = "agent_thought";
    } else {
      chunk_kind = "user_message";
    }
    ApplyChunk(turn_id, chunk_kind, text);
    return;
  }
  FlushChunk(true);
  if (update_type == "tool_call" || update_type == "tool_call_update") {
    ApplyToolCall(turn_id, object);
  } else if (update_type == "plan" || update_type == "plan_update") {
    ApplyPlan(turn_id, object);
  } else if (update_type == "usage_update") {
    ApplyUsage(turn_id, object);
  } else {
    ApplyGenericUpdate(turn_id, update);
  }
}

void AcpItemAssembler::ApplyChunk(std::string_view turn_id,
                                  std::string_view chunk_kind,
                                  std::string_view text) {
  if (text.empty()) {
    return;
  }
  const bool prelude = turn_id.empty();
  const std::string effective_kind =
      prelude ? std::string("runtime_notice") : std::string(chunk_kind);
  const bool continue_chunk =
      active_chunk_item_.has_value() &&
      open_chunk_kind_ == effective_kind &&
      active_chunk_item_->turn_id == turn_id;
  if (!continue_chunk) {
    FlushChunk(true);
    active_chunk_item_ = MakeItem(turn_id, effective_kind);
    if (prelude) {
      active_chunk_item_->payload["startup"] = true;
    }
    active_chunk_text_.clear();
    open_chunk_kind_ = effective_kind;
  }
  const std::size_t available =
      active_chunk_text_.size() >= kMaxTextBytes
          ? 0
          : kMaxTextBytes - active_chunk_text_.size();
  if (available == 0) {
    active_chunk_item_->truncated = true;
  } else {
    const std::size_t take = std::min(available, text.size());
    active_chunk_text_.append(text.substr(0, take));
    if (take < text.size()) {
      active_chunk_item_->truncated = true;
    }
    active_chunk_item_->payload["text"] = active_chunk_text_;
    EmitDelta(*active_chunk_item_, text.substr(0, take));
  }
  active_chunk_item_->completed = false;
  FitPayload(&*active_chunk_item_);
  EmitUpsert(*active_chunk_item_);
}

void AcpItemAssembler::ApplyToolCall(std::string_view turn_id,
                                     const boost::json::object& update) {
  const std::string tool_call_id = GetStringOrEmpty(update, "toolCallId");
  if (tool_call_id.empty()) {
    ApplyGenericUpdate(turn_id, boost::json::value(update));
    return;
  }
  auto it = tool_calls_.find(tool_call_id);
  protocol::SessionItem* item = nullptr;
  if (it == tool_calls_.end()) {
    protocol::SessionItem created = MakeItem(turn_id, "tool_call");
    created.payload = CopyFieldsExcept(update, "sessionUpdate");
    created.payload["toolCallId"] = tool_call_id;
    const std::string status = GetStringOrEmpty(update, "status");
    created.completed = IsTerminalToolStatus(status);
    created.truncated = false;
    FitPayload(&created);
    auto [inserted, ok] = tool_calls_.emplace(tool_call_id, std::move(created));
    (void)ok;
    item = &inserted->second;
  } else {
    item = &it->second;
    boost::json::object merged = item->payload;
    for (const auto& [key, value] : update) {
      if (key == "sessionUpdate") {
        continue;
      }
      merged[key] = value;
    }
    item->payload = std::move(merged);
    if (update.if_contains("status") != nullptr) {
      item->completed = IsTerminalToolStatus(
          GetStringOrEmpty(update, "status"));
    }
    FitPayload(item);
  }
  EmitUpsert(*item);
}

void AcpItemAssembler::ApplyPlan(std::string_view turn_id,
                                 const boost::json::object& update) {
  const std::string key(turn_id);
  auto it = plans_.find(key);
  protocol::SessionItem* item = nullptr;
  if (it == plans_.end()) {
    protocol::SessionItem created = MakeItem(turn_id, "plan");
    created.payload = CopyFieldsExcept(update, "sessionUpdate");
    created.completed = false;
    FitPayload(&created);
    auto [inserted, ok] = plans_.emplace(key, std::move(created));
    (void)ok;
    item = &inserted->second;
  } else {
    item = &it->second;
    boost::json::object merged = item->payload;
    for (const auto& [name, value] : update) {
      if (name == "sessionUpdate") {
        continue;
      }
      merged[name] = value;
    }
    item->payload = std::move(merged);
    FitPayload(item);
  }
  EmitUpsert(*item);
}

void AcpItemAssembler::ApplyUsage(std::string_view turn_id,
                                  const boost::json::object& update) {
  const std::string key(turn_id);
  auto it = usages_.find(key);
  protocol::SessionItem* item = nullptr;
  if (it == usages_.end()) {
    protocol::SessionItem created = MakeItem(turn_id, "usage");
    created.payload = CopyFieldsExcept(update, "sessionUpdate");
    created.completed = false;
    FitPayload(&created);
    auto [inserted, ok] = usages_.emplace(key, std::move(created));
    (void)ok;
    item = &inserted->second;
  } else {
    item = &it->second;
    item->payload = CopyFieldsExcept(update, "sessionUpdate");
    FitPayload(item);
  }
  EmitUpsert(*item);
}

void AcpItemAssembler::ApplyGenericUpdate(
    std::string_view turn_id, const boost::json::value& update) {
  protocol::SessionItem item = MakeItem(turn_id, "runtime_notice");
  item.payload["session_update"] = update;
  item.completed = true;
  FitPayload(&item);
  EmitUpsert(item);
}

void AcpItemAssembler::AddError(std::string_view turn_id,
                                std::string_view code,
                                std::string_view message) {
  FlushChunk(true);
  protocol::SessionItem item = MakeItem(turn_id, "error");
  item.payload["code"] = std::string(code);
  item.payload["message"] = std::string(message);
  item.completed = true;
  FitPayload(&item);
  EmitUpsert(item);
}

void AcpItemAssembler::FinishTurn(std::string_view turn_id,
                                  std::string_view stop_reason,
                                  std::string_view error_code,
                                  std::string_view error_message) {
  FlushChunk(true);
  protocol::SessionItem item = MakeItem(turn_id, "turn_end");
  item.payload["stop_reason"] = std::string(stop_reason);
  if (!error_code.empty()) {
    item.payload["error_code"] = std::string(error_code);
  }
  if (!error_message.empty()) {
    item.payload["error_message"] = std::string(error_message);
  }
  item.completed = true;
  FitPayload(&item);
  EmitUpsert(item);
  if (active_turn_id_ == turn_id) {
    active_turn_id_.clear();
  }
}

}  // namespace agent_hub::worker
