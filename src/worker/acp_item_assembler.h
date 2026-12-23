#ifndef AGENT_HUB_SRC_WORKER_ACP_ITEM_ASSEMBLER_H_
#define AGENT_HUB_SRC_WORKER_ACP_ITEM_ASSEMBLER_H_

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <boost/json/value.hpp>

#include "protocol/messages.h"

namespace agent_hub::worker {

// Translates ACP session/update notifications into stable session items and
// ephemeral text deltas. Item IDs and item sequences are assigned once per
// item and stay stable across upserts.
class AcpItemAssembler {
 public:
  struct Callbacks {
    std::function<void(const protocol::SessionItem&)> upsert;
    std::function<void(const protocol::SessionDelta&)> delta;
  };

  AcpItemAssembler(std::string session_id, Callbacks callbacks);

  void BeginTurn(std::string_view turn_id, std::string_view prompt);
  void ApplyUpdate(std::string_view turn_id,
                   const boost::json::value& update);
  void AddError(std::string_view turn_id, std::string_view code,
                std::string_view message);
  void FinishTurn(std::string_view turn_id, std::string_view stop_reason,
                  std::string_view error_code = {},
                  std::string_view error_message = {});

 private:
  protocol::SessionItem MakeItem(std::string_view turn_id,
                                 std::string_view kind);
  void EmitUpsert(const protocol::SessionItem& item);
  void EmitDelta(const protocol::SessionItem& item, std::string_view delta);
  void FitPayload(protocol::SessionItem* item);
  void FlushChunk(bool completed);
  void ApplyChunk(std::string_view turn_id, std::string_view chunk_kind,
                  std::string_view text);
  void ApplyToolCall(std::string_view turn_id, const boost::json::object& update);
  void ApplyPlan(std::string_view turn_id, const boost::json::object& update);
  void ApplyUsage(std::string_view turn_id, const boost::json::object& update);
  void ApplyGenericUpdate(std::string_view turn_id,
                          const boost::json::value& update);

  std::string session_id_;
  Callbacks callbacks_;
  std::int64_t next_seq_ = 1;
  std::string active_turn_id_;
  std::string open_chunk_kind_;
  std::optional<protocol::SessionItem> active_chunk_item_;
  std::string active_chunk_text_;
  std::map<std::string, protocol::SessionItem> tool_calls_;
  std::map<std::string, protocol::SessionItem> plans_;
  std::map<std::string, protocol::SessionItem> usages_;
};

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_ACP_ITEM_ASSEMBLER_H_
