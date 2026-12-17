#ifndef AGENT_HUB_SRC_WORKER_SPOOL_H_
#define AGENT_HUB_SRC_WORKER_SPOOL_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json/value.hpp>

#include "common/result.h"

namespace agent_hub::worker {

// Error text returned by Spool::Append when the configured size cap is hit.
inline constexpr char kSpoolFullError[] = "spool_full";

struct SpoolEvent {
  std::string session_id;
  std::int64_t seq = 0;
  std::string event_type;
  boost::json::value payload;
};

// Append-only local event journal. Events are framed as length-prefixed JSON
// records so payload text is binary-safe; acknowledgements either append an
// ack record or compact the file once drained. The spool is the worker's only
// durable state and assigns per-session sequence numbers across restarts.
class Spool {
 public:
  Spool(std::string path, std::size_t max_bytes);
  ~Spool();

  Spool(const Spool&) = delete;
  Spool& operator=(const Spool&) = delete;

  // Loads an existing spool and trims a partial trailing record left by a
  // crash. Returns false with an error on unreadable or corrupt records.
  bool Open(std::string* error);
  void Close();

  // Appends one event with the next per-session sequence number. Returns a
  // failure when the spool is full or the write fails.
  common::Result<SpoolEvent> Append(std::string session_id,
                                    std::string event_type,
                                    boost::json::value payload);

  // Removes spooled events at or below the hub's acknowledged cursor.
  void Acknowledge(std::string_view session_id, std::int64_t acked_seq);

  // Returns unacknowledged events ordered by session id and sequence number.
  std::vector<SpoolEvent> Pending() const;

  // Returns each known session's last contiguous confirmed sequence number
  // for the hello handshake; sessions without a confirmed event are omitted.
  std::map<std::string, std::int64_t> ResumeCursors() const;

 private:
  bool AppendRecord(const std::string& record, std::string* error);
  bool Compact(std::string* error);
  bool EraseAcknowledged(const std::string& session_id,
                         std::int64_t acked_seq);

  std::string path_;
  std::size_t max_bytes_ = 0;
  std::size_t size_bytes_ = 0;
  bool opened_ = false;
  std::map<std::string, std::map<std::int64_t, SpoolEvent>> pending_;
  std::map<std::string, std::int64_t> next_seq_;
};

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_SPOOL_H_
