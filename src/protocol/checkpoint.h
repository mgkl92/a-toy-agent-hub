#ifndef AGENT_HUB_SRC_PROTOCOL_CHECKPOINT_H_
#define AGENT_HUB_SRC_PROTOCOL_CHECKPOINT_H_

#include <cstdint>
#include <string>
#include <string_view>

#include <boost/json/object.hpp>

#include "common/result.h"
#include "protocol/messages.h"

namespace agent_hub::protocol {

struct BuiltCheckpoint {
  boost::json::object checkpoint;
  std::string dropped_fields_note;
};

struct ValidatedCheckpoint {
  std::int64_t task_id = 0;
  std::string source_machine;
  std::string dropped_fields_note;
};

// Converts a task session's ledger events into the neutral handoff
// checkpoint structure. Runtime-specific fields on recognized transcript
// events are dropped and listed in dropped_fields_note.
common::Result<BuiltCheckpoint> BuildNeutralCheckpoint(
    const CheckpointExportRequest& request, std::string_view source_machine);

// Validates a neutral checkpoint object and returns its identifying fields
// and dropped-fields note.
common::Result<ValidatedCheckpoint> ValidateNeutralCheckpoint(
    const boost::json::object& checkpoint);

}  // namespace agent_hub::protocol

#endif  // AGENT_HUB_SRC_PROTOCOL_CHECKPOINT_H_
