#ifndef AGENT_HUB_SRC_HUB_STORE_H_
#define AGENT_HUB_SRC_HUB_STORE_H_

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/json/value.hpp>
#include <boost/system/error_code.hpp>

#include "hub/sqlite.h"
#include "protocol/messages.h"

namespace agent_hub::hub {

struct CursorAck {
  std::string session_id;
  std::int64_t acked_seq = 0;
};

struct AcceptedEvent {
  std::int64_t id = 0;
  std::string session_id;
  std::int64_t seq = 0;
  std::string event_type;
  boost::json::value payload;
  std::int64_t received_at_ms = 0;
};

struct EventBatchResult {
  std::vector<CursorAck> acks;
  std::vector<AcceptedEvent> accepted;
};

// Owns the SQLite ledger. All writes are serialized on one writer thread
// behind a bounded queue; reads use a dedicated read-only connection guarded
// by a mutex. Completion callbacks are posted to the io_context, never run on
// the writer thread.
class Store {
 public:
  static constexpr std::int64_t kOnlineThresholdMs = 15000;
  static constexpr std::size_t kMaxPendingWrites = 1024;

  Store(boost::asio::io_context* io, std::string db_path);
  ~Store();

  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;

  // Opens the database, applies migrations and starts the writer thread.
  // Must be called once before any other method.
  bool Open(std::string* error);

  // Drains already queued writes and stops the writer thread.
  void Close();

  using Completion = std::function<void(boost::system::error_code)>;

  void UpsertMachine(const protocol::Hello& hello, std::string token_hash,
                     Completion complete);
  void TouchMachine(std::string machine_id, std::int64_t seen_ms,
                    Completion complete);
  void RecordEventBatch(
      std::string machine_id, std::vector<protocol::IncomingEvent> events,
      std::function<void(boost::system::error_code, EventBatchResult)>
          complete);

  bool SnapshotMachines(std::int64_t now_ms, boost::json::value* out,
                        std::string* error);
  bool SnapshotSessions(boost::json::value* out, std::string* error);
  bool SnapshotEvents(int limit, boost::json::value* out, std::string* error);
  bool SnapshotTasks(boost::json::value* out, std::string* error);
  bool SnapshotLeases(boost::json::value* out, std::string* error);
  bool SnapshotGates(boost::json::value* out, std::string* error);
  bool SnapshotCheckpoints(boost::json::value* out, std::string* error);

 private:
  struct WriteOp {
    std::function<boost::system::error_code(sqlite3*)> run;
    std::function<void(boost::system::error_code)> complete;
  };

  // Queues a write; reports backpressure through the completion callback when
  // the bounded queue is full or the store is shutting down.
  void Enqueue(WriteOp op);
  void WriterLoop();
  bool Migrate(std::string* error);

  boost::asio::io_context* io_;
  std::string db_path_;
  SqliteConnection writer_db_;
  std::unique_ptr<SqliteConnection> read_db_;
  std::mutex read_mutex_;

  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<WriteOp> queue_;
  bool stop_requested_ = false;
  bool opened_ = false;
  std::thread writer_thread_;
};

}  // namespace agent_hub::hub

#endif  // AGENT_HUB_SRC_HUB_STORE_H_
