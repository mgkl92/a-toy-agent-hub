#ifndef AGENT_HUB_SRC_WORKER_PI_WEB_HISTORY_H_
#define AGENT_HUB_SRC_WORKER_PI_WEB_HISTORY_H_

#include "protocol/messages.h"
#include "worker/config.h"

namespace agent_hub::worker {

// Lists Pi Web session summaries from the configured local Pi Web agent
// directory. Only metadata is returned; transcripts remain on the worker.
protocol::PiWebHistoryListResult ListPiWebHistory(
    const WorkerConfig& config,
    const protocol::PiWebHistoryListRequest& request);

// Reads one bounded page of a Pi Web transcript, scanning backwards from
// before_offset (or the end of the file when before_offset is zero). The
// worker never accepts transcript paths from the hub.
protocol::PiWebHistoryReadResult ReadPiWebHistory(
    const WorkerConfig& config,
    const protocol::PiWebHistoryReadRequest& request);

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_PI_WEB_HISTORY_H_
