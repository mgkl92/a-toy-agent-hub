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

#include "common/crypto.h"
#include "common/result.h"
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

// Filters for the read-only event mirror snapshot.
struct EventQuery {
  int limit = 200;
  std::string machine_id;
  std::string session_id;
  std::int64_t task_id = 0;
  std::string search;
};

// Owns the SQLite ledger. All database work is serialized on one worker
// thread behind a bounded queue; writes use the read-write connection and
// queries use the read-only connection guarded by a mutex. Completion
// callbacks are posted to the io_context, never run on the worker thread.
class Store {
 public:
  static constexpr std::int64_t kOnlineThresholdMs = 15000;
  static constexpr std::size_t kMaxPendingDbOps = 1024;

  Store(boost::asio::io_context* io, std::string db_path);
  ~Store();

  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;

  // Opens the database, applies migrations and starts the worker thread.
  // Must be called once before any other method.
  bool Open(std::string* error);

  // Drains already queued database work and stops the worker thread.
  void Close();

  using Completion = std::function<void(boost::system::error_code)>;
  using SnapshotCompletion =
      std::function<void(common::Result<boost::json::value>)>;
  using BoolCompletion = std::function<void(common::Result<bool>)>;

  void UpsertMachine(const protocol::Hello& hello,
                     common::Sha256Digest token_hash, Completion complete);
  void TouchMachine(std::string machine_id, std::int64_t seen_ms,
                    Completion complete);
  void RecordEventBatch(
      std::string machine_id, std::vector<protocol::IncomingEvent> events,
      std::function<void(boost::system::error_code, EventBatchResult)>
          complete);

  // Asynchronous read-only snapshots. Queries run on the database worker
  // thread and complete on the io_context.
  void SnapshotMachinesAsync(std::int64_t now_ms,
                             SnapshotCompletion complete);
  void SnapshotSessionsAsync(SnapshotCompletion complete);
  void SnapshotEventsAsync(EventQuery query, SnapshotCompletion complete);
  void SnapshotTasksAsync(SnapshotCompletion complete);
  void SnapshotLeasesAsync(SnapshotCompletion complete);
  void SnapshotGatesAsync(SnapshotCompletion complete);
  void SnapshotCheckpointsAsync(SnapshotCompletion complete);

  // Returns whether the machine's configured token is revoked in the
  // ledger. A different token hash for the same machine is treated as a
  // rotated credential and is not revoked. Unknown machines are reported as
  // not revoked.
  void IsMachineRevokedAsync(std::string machine_id,
                             common::Sha256Digest token_hash,
                             BoolCompletion complete);
  // Marks a machine revoked. The value is true when a machine row existed.
  void RevokeMachineAsync(std::string machine_id, BoolCompletion complete);

 private:
  struct DbOp {
    std::function<boost::system::error_code(sqlite3*)> run;
    std::function<void(boost::system::error_code)> complete;
  };

  template <typename T>
  void SubmitDb(std::function<common::Result<T>(sqlite3*)> work,
                std::function<void(common::Result<T>)> complete);
  void SubmitSnapshot(
      std::function<common::Result<boost::json::value>(SqliteConnection*)>
          query,
      SnapshotCompletion complete);

  // Queues database work; reports backpressure through the completion
  // callback when the bounded queue is full or the store is shutting down.
  void Enqueue(DbOp op);
  void DbWorkerLoop();
  bool Migrate(std::string* error);

  boost::asio::io_context* io_;
  std::string db_path_;
  SqliteConnection writer_db_;
  std::unique_ptr<SqliteConnection> read_db_;
  std::mutex read_mutex_;

  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<DbOp> queue_;
  bool stop_requested_ = false;
  bool opened_ = false;
  std::thread db_thread_;
};

}  // namespace agent_hub::hub

#endif  // AGENT_HUB_SRC_HUB_STORE_H_
