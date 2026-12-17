#include "hub/store.h"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/post.hpp>
#include <boost/json.hpp>
#include <boost/system/error_code.hpp>
#include <glog/logging.h>

#include "common/time.h"

namespace agent_hub::hub {
namespace {

constexpr int kSchemaVersion = 1;

constexpr char kSchemaSql[] = R"SQL(
BEGIN IMMEDIATE;
CREATE TABLE IF NOT EXISTS machines (
  machine_id TEXT PRIMARY KEY,
  display_name TEXT NOT NULL DEFAULT '',
  os TEXT NOT NULL DEFAULT '',
  arch TEXT NOT NULL DEFAULT '',
  worker_version TEXT NOT NULL DEFAULT '',
  capabilities_json TEXT NOT NULL DEFAULT '[]',
  token_hash TEXT NOT NULL DEFAULT '',
  revoked INTEGER NOT NULL DEFAULT 0,
  first_seen_ms INTEGER NOT NULL,
  last_seen_ms INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS sessions (
  machine_id TEXT NOT NULL,
  session_id TEXT NOT NULL,
  runtime TEXT NOT NULL DEFAULT '',
  label TEXT NOT NULL DEFAULT '',
  working_dir TEXT NOT NULL DEFAULT '',
  state TEXT NOT NULL DEFAULT '',
  last_event_ms INTEGER,
  acked_seq INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY (machine_id, session_id),
  FOREIGN KEY (machine_id) REFERENCES machines(machine_id) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS events (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  machine_id TEXT NOT NULL,
  session_id TEXT NOT NULL,
  seq INTEGER NOT NULL,
  event_type TEXT NOT NULL,
  payload_json TEXT NOT NULL,
  received_at_ms INTEGER NOT NULL,
  UNIQUE (machine_id, session_id, seq),
  FOREIGN KEY (machine_id, session_id)
    REFERENCES sessions(machine_id, session_id) ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS events_received_idx ON events(received_at_ms);
CREATE TABLE IF NOT EXISTS tasks (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  title TEXT NOT NULL DEFAULT '',
  goal TEXT NOT NULL DEFAULT '',
  repo TEXT NOT NULL DEFAULT '',
  base_ref TEXT NOT NULL DEFAULT '',
  branch TEXT NOT NULL DEFAULT '',
  required_capabilities_json TEXT NOT NULL DEFAULT '[]',
  path_scope_json TEXT NOT NULL DEFAULT '[]',
  state TEXT NOT NULL DEFAULT 'pending',
  owner_machine TEXT NOT NULL DEFAULT '',
  owner_session TEXT NOT NULL DEFAULT '',
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS leases (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  repo TEXT NOT NULL DEFAULT '',
  path_glob TEXT NOT NULL DEFAULT '',
  holder_machine TEXT NOT NULL DEFAULT '',
  holder_session TEXT NOT NULL DEFAULT '',
  task_id INTEGER NOT NULL DEFAULT 0,
  granted_at_ms INTEGER NOT NULL,
  expires_at_ms INTEGER NOT NULL,
  state TEXT NOT NULL DEFAULT 'active'
);
CREATE TABLE IF NOT EXISTS gates (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  task_id INTEGER NOT NULL DEFAULT 0,
  machine_id TEXT NOT NULL DEFAULT '',
  session_id TEXT NOT NULL DEFAULT '',
  operation_json TEXT NOT NULL DEFAULT '{}',
  risk_reason TEXT NOT NULL DEFAULT '',
  state TEXT NOT NULL DEFAULT 'pending',
  decided_by TEXT NOT NULL DEFAULT '',
  decided_at_ms INTEGER,
  created_at_ms INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS checkpoints (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  task_id INTEGER NOT NULL DEFAULT 0,
  source_machine TEXT NOT NULL DEFAULT '',
  payload_json TEXT NOT NULL DEFAULT '{}',
  dropped_fields_note TEXT NOT NULL DEFAULT '',
  created_at_ms INTEGER NOT NULL
);
PRAGMA user_version = 1;
COMMIT;
)SQL";

boost::system::error_code SqlError(int rc) {
  return boost::system::error_code(rc, boost::system::generic_category());
}

boost::system::error_code ExecOn(sqlite3* db, const char* sql) {
  char* message = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &message);
  if (message != nullptr) {
    sqlite3_free(message);
  }
  if (rc != SQLITE_OK) {
    return SqlError(rc);
  }
  return {};
}

SqliteStatement PrepareOn(sqlite3* db, const char* sql,
                          boost::system::error_code* ec) {
  sqlite3_stmt* stmt = nullptr;
  const int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    if (ec != nullptr) {
      *ec = SqlError(rc);
    }
    return SqliteStatement();
  }
  return SqliteStatement(stmt);
}

boost::json::value ParseStoredJson(const std::string& text) {
  boost::json::value value;
  if (!protocol::ParseJson(text, &value, nullptr)) {
    return boost::json::value();
  }
  return value;
}

bool CheckStep(int rc, int expected, boost::system::error_code* ec) {
  if (rc == expected) {
    return true;
  }
  if (ec != nullptr) {
    *ec = SqlError(rc);
  }
  return false;
}

}  // namespace

Store::Store(boost::asio::io_context* io, std::string db_path)
    : io_(io), db_path_(std::move(db_path)) {}

Store::~Store() { Close(); }

bool Store::Open(std::string* error) {
  if (opened_) {
    return true;
  }
  if (!writer_db_.Open(db_path_, false)) {
    if (error != nullptr) {
      *error = writer_db_.last_error();
    }
    return false;
  }
  if (!writer_db_.Exec("PRAGMA journal_mode=WAL;") ||
      !writer_db_.Exec("PRAGMA synchronous=NORMAL;") ||
      !writer_db_.Exec("PRAGMA foreign_keys=ON;") ||
      !writer_db_.Exec("PRAGMA busy_timeout=5000;")) {
    if (error != nullptr) {
      *error = writer_db_.last_error();
    }
    writer_db_.Close();
    return false;
  }
  if (!Migrate(error)) {
    writer_db_.Close();
    return false;
  }
  read_db_ = std::make_unique<SqliteConnection>();
  if (!read_db_->Open(db_path_, true)) {
    if (error != nullptr) {
      *error = read_db_->last_error();
    }
    read_db_.reset();
    writer_db_.Close();
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    queue_.clear();
    stop_requested_ = false;
  }
  opened_ = true;
  writer_thread_ = std::thread(&Store::WriterLoop, this);
  return true;
}

void Store::Close() {
  if (!opened_) {
    return;
  }
  opened_ = false;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    stop_requested_ = true;
  }
  queue_cv_.notify_all();
  if (writer_thread_.joinable()) {
    writer_thread_.join();
  }
  {
    std::lock_guard<std::mutex> lock(read_mutex_);
    if (read_db_ != nullptr) {
      read_db_->Close();
      read_db_.reset();
    }
  }
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    queue_.clear();
    stop_requested_ = false;
  }
  writer_db_.Close();
}

bool Store::Migrate(std::string* error) {
  std::int64_t version = 0;
  {
    SqliteStatement stmt = writer_db_.Prepare("PRAGMA user_version;", error);
    if (!stmt) {
      return false;
    }
    if (stmt.Step() != SQLITE_ROW) {
      if (error != nullptr) {
        *error = "failed to read schema version";
      }
      return false;
    }
    version = stmt.ColumnInt64(0);
  }
  if (version == kSchemaVersion) {
    return true;
  }
  if (version > kSchemaVersion) {
    if (error != nullptr) {
      *error = "database schema is newer than this hub";
    }
    return false;
  }
  if (version == 0) {
    std::string exec_error;
    if (!writer_db_.Exec(kSchemaSql, &exec_error)) {
      if (error != nullptr) {
        *error = "migration failed: " + exec_error;
      }
      return false;
    }
    return true;
  }
  if (error != nullptr) {
    *error = "no migration path from schema version " + std::to_string(version);
  }
  return false;
}

void Store::Enqueue(WriteOp op) {
  bool queued = false;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (!stop_requested_ && queue_.size() < kMaxPendingWrites) {
      queue_.push_back(std::move(op));
      queued = true;
    }
  }
  if (queued) {
    queue_cv_.notify_one();
    return;
  }
  if (op.complete) {
    auto complete = std::move(op.complete);
    boost::asio::post(*io_, [complete = std::move(complete)]() mutable {
      complete(boost::system::errc::make_error_code(
          boost::system::errc::no_buffer_space));
    });
  }
}

void Store::WriterLoop() {
  for (;;) {
    WriteOp op;
    {
      std::unique_lock<std::mutex> lock(queue_mutex_);
      queue_cv_.wait(lock,
                     [this]() { return stop_requested_ || !queue_.empty(); });
      if (queue_.empty()) {
        break;
      }
      op = std::move(queue_.front());
      queue_.pop_front();
    }
    boost::system::error_code ec =
        op.run ? op.run(writer_db_.get()) : boost::system::error_code();
    if (op.complete) {
      boost::asio::post(
          *io_, [complete = std::move(op.complete), ec]() mutable {
            complete(ec);
          });
    }
  }
}

void Store::UpsertMachine(const protocol::Hello& hello, std::string token_hash,
                          Completion complete) {
  const std::int64_t now_ms = common::NowMillis();
  boost::json::array capabilities;
  for (const std::string& capability : hello.capabilities) {
    capabilities.push_back(boost::json::value(std::string_view(capability)));
  }
  std::string capabilities_json = protocol::SerializeJson(capabilities);

  WriteOp op;
  op.run = [hello, token_hash = std::move(token_hash), capabilities_json =
                                                     std::move(capabilities_json),
            now_ms](sqlite3* db) mutable -> boost::system::error_code {
    boost::system::error_code ec;
    SqliteStatement stmt = PrepareOn(
        db,
        "INSERT INTO machines (machine_id, display_name, os, arch, "
        "worker_version, capabilities_json, token_hash, revoked, first_seen_ms, "
        "last_seen_ms) VALUES (?, ?, ?, ?, ?, ?, ?, 0, ?, ?) "
        "ON CONFLICT(machine_id) DO UPDATE SET display_name = excluded.display_name, "
        "os = excluded.os, arch = excluded.arch, "
        "worker_version = excluded.worker_version, "
        "capabilities_json = excluded.capabilities_json, "
        "token_hash = excluded.token_hash, revoked = 0, "
        "last_seen_ms = excluded.last_seen_ms;",
        &ec);
    if (!stmt) {
      return ec;
    }
    stmt.BindText(1, hello.machine_id);
    stmt.BindText(2, hello.hostname);
    stmt.BindText(3, hello.os);
    stmt.BindText(4, hello.arch);
    stmt.BindText(5, hello.worker_version);
    stmt.BindText(6, capabilities_json);
    stmt.BindText(7, token_hash);
    stmt.BindInt64(8, now_ms);
    stmt.BindInt64(9, now_ms);
    if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
      return ec;
    }
    return {};
  };
  op.complete = std::move(complete);
  Enqueue(std::move(op));
}

void Store::TouchMachine(std::string machine_id, std::int64_t seen_ms,
                         Completion complete) {
  WriteOp op;
  op.run = [machine_id = std::move(machine_id),
            seen_ms](sqlite3* db) -> boost::system::error_code {
    boost::system::error_code ec;
    SqliteStatement stmt = PrepareOn(
        db, "UPDATE machines SET last_seen_ms = ? WHERE machine_id = ?;", &ec);
    if (!stmt) {
      return ec;
    }
    stmt.BindInt64(1, seen_ms);
    stmt.BindText(2, machine_id);
    const int rc = stmt.Step();
    if (rc != SQLITE_DONE) {
      return SqlError(rc);
    }
    return {};
  };
  op.complete = std::move(complete);
  Enqueue(std::move(op));
}

void Store::RecordEventBatch(
    std::string machine_id, std::vector<protocol::IncomingEvent> events,
    std::function<void(boost::system::error_code, EventBatchResult)> complete) {
  const std::int64_t received_at_ms = common::NowMillis();
  auto result = std::make_shared<EventBatchResult>();

  WriteOp op;
  op.run = [machine_id, events = std::move(events), received_at_ms,
            result](sqlite3* db) mutable -> boost::system::error_code {
    if (events.empty()) {
      return {};
    }
    boost::system::error_code ec = ExecOn(db, "BEGIN IMMEDIATE;");
    if (ec) {
      return ec;
    }
    std::vector<std::string> touched_sessions;
    auto fail = [&](boost::system::error_code error) {
      ExecOn(db, "ROLLBACK;");
      result->acks.clear();
      result->accepted.clear();
      return error;
    };

    for (protocol::IncomingEvent& event : events) {
      // Ensure the session row exists before the event references it.
      {
        SqliteStatement session_stmt = PrepareOn(
            db,
            "INSERT INTO sessions (machine_id, session_id, last_event_ms, "
            "acked_seq) VALUES (?, ?, NULL, 0) "
            "ON CONFLICT(machine_id, session_id) DO NOTHING;",
            &ec);
        if (!session_stmt) {
          return fail(ec);
        }
        session_stmt.BindText(1, machine_id);
        session_stmt.BindText(2, event.session_id);
        if (!CheckStep(session_stmt.Step(), SQLITE_DONE, &ec)) {
          return fail(ec);
        }
      }

      const std::string payload_json = protocol::SerializeJson(event.payload);
      int insert_rc = SQLITE_OK;
      {
        SqliteStatement event_stmt = PrepareOn(
            db,
            "INSERT OR IGNORE INTO events (machine_id, session_id, seq, "
            "event_type, payload_json, received_at_ms) VALUES (?, ?, ?, ?, ?, ?);",
            &ec);
        if (!event_stmt) {
          return fail(ec);
        }
        event_stmt.BindText(1, machine_id);
        event_stmt.BindText(2, event.session_id);
        event_stmt.BindInt64(3, event.seq);
        event_stmt.BindText(4, event.event_type);
        event_stmt.BindText(5, payload_json);
        event_stmt.BindInt64(6, received_at_ms);
        insert_rc = event_stmt.Step();
        if (insert_rc != SQLITE_DONE) {
          return fail(SqlError(insert_rc));
        }
      }

      const bool inserted = sqlite3_changes(db) > 0;
      if (inserted) {
        AcceptedEvent accepted;
        accepted.id = sqlite3_last_insert_rowid(db);
        accepted.session_id = event.session_id;
        accepted.seq = event.seq;
        accepted.event_type = event.event_type;
        accepted.payload = std::move(event.payload);
        accepted.received_at_ms = received_at_ms;
        result->accepted.push_back(std::move(accepted));
      }

      // Advance the session cursor and last event time even for out-of-order
      // sequence numbers; duplicates keep the previous maximum.
      {
        SqliteStatement update_stmt = PrepareOn(
            db,
            "UPDATE sessions SET "
            "last_event_ms = MAX(COALESCE(last_event_ms, 0), ?), "
            "acked_seq = MAX(acked_seq, ?) "
            "WHERE machine_id = ? AND session_id = ?;",
            &ec);
        if (!update_stmt) {
          return fail(ec);
        }
        update_stmt.BindInt64(1, received_at_ms);
        update_stmt.BindInt64(2, event.seq);
        update_stmt.BindText(3, machine_id);
        update_stmt.BindText(4, event.session_id);
        if (!CheckStep(update_stmt.Step(), SQLITE_DONE, &ec)) {
          return fail(ec);
        }
      }

      if (std::find(touched_sessions.begin(), touched_sessions.end(),
                    event.session_id) == touched_sessions.end()) {
        touched_sessions.push_back(event.session_id);
      }
    }

    for (const std::string& session_id : touched_sessions) {
      SqliteStatement select_stmt = PrepareOn(
          db,
          "SELECT acked_seq FROM sessions WHERE machine_id = ? AND "
          "session_id = ?;",
          &ec);
      if (!select_stmt) {
        return fail(ec);
      }
      select_stmt.BindText(1, machine_id);
      select_stmt.BindText(2, session_id);
      const int rc = select_stmt.Step();
      if (rc != SQLITE_ROW) {
        return fail(SqlError(rc));
      }
      CursorAck ack;
      ack.session_id = session_id;
      ack.acked_seq = select_stmt.ColumnInt64(0);
      result->acks.push_back(std::move(ack));
    }

    ec = ExecOn(db, "COMMIT;");
    if (ec) {
      return fail(ec);
    }
    return {};
  };
  op.complete = [complete = std::move(complete), result](
                    boost::system::error_code ec) {
    if (complete) {
      if (ec) {
        complete(ec, EventBatchResult{});
      } else {
        complete(ec, std::move(*result));
      }
    }
  };
  Enqueue(std::move(op));
}

bool Store::SnapshotMachines(std::int64_t now_ms, boost::json::value* out,
                             std::string* error) {
  std::lock_guard<std::mutex> lock(read_mutex_);
  if (read_db_ == nullptr) {
    if (error != nullptr) {
      *error = "store is not open";
    }
    return false;
  }
  SqliteStatement stmt = read_db_->Prepare(
      "SELECT machine_id, display_name, os, arch, worker_version, "
      "capabilities_json, revoked, first_seen_ms, last_seen_ms "
      "FROM machines ORDER BY machine_id;",
      error);
  if (!stmt) {
    return false;
  }
  boost::json::array array;
  int rc = SQLITE_OK;
  while ((rc = stmt.Step()) == SQLITE_ROW) {
    boost::json::object object;
    const std::int64_t last_seen_ms = stmt.ColumnInt64(8);
    object["machine_id"] = stmt.ColumnText(0);
    object["display_name"] = stmt.ColumnText(1);
    object["os"] = stmt.ColumnText(2);
    object["arch"] = stmt.ColumnText(3);
    object["worker_version"] = stmt.ColumnText(4);
    object["capabilities"] = ParseStoredJson(stmt.ColumnText(5));
    object["revoked"] = stmt.ColumnInt64(6) != 0;
    object["first_seen_ms"] = stmt.ColumnInt64(7);
    object["last_seen_ms"] = last_seen_ms;
    object["online"] = (now_ms - last_seen_ms) <= kOnlineThresholdMs;
    array.push_back(std::move(object));
  }
  if (rc != SQLITE_DONE) {
    if (error != nullptr) {
      *error = read_db_->last_error();
    }
    return false;
  }
  *out = std::move(array);
  return true;
}

bool Store::SnapshotSessions(boost::json::value* out, std::string* error) {
  std::lock_guard<std::mutex> lock(read_mutex_);
  if (read_db_ == nullptr) {
    if (error != nullptr) {
      *error = "store is not open";
    }
    return false;
  }
  SqliteStatement stmt = read_db_->Prepare(
      "SELECT machine_id, session_id, runtime, label, working_dir, state, "
      "last_event_ms, acked_seq FROM sessions "
      "ORDER BY machine_id, session_id;",
      error);
  if (!stmt) {
    return false;
  }
  boost::json::array array;
  int rc = SQLITE_OK;
  while ((rc = stmt.Step()) == SQLITE_ROW) {
    boost::json::object object;
    object["machine_id"] = stmt.ColumnText(0);
    object["session_id"] = stmt.ColumnText(1);
    object["runtime"] = stmt.ColumnText(2);
    object["label"] = stmt.ColumnText(3);
    object["working_dir"] = stmt.ColumnText(4);
    object["state"] = stmt.ColumnText(5);
    if (stmt.IsNull(6)) {
      object["last_event_ms"] = nullptr;
    } else {
      object["last_event_ms"] = stmt.ColumnInt64(6);
    }
    object["acked_seq"] = stmt.ColumnInt64(7);
    array.push_back(std::move(object));
  }
  if (rc != SQLITE_DONE) {
    if (error != nullptr) {
      *error = read_db_->last_error();
    }
    return false;
  }
  *out = std::move(array);
  return true;
}

bool Store::SnapshotEvents(int limit, boost::json::value* out,
                           std::string* error) {
  std::lock_guard<std::mutex> lock(read_mutex_);
  if (read_db_ == nullptr) {
    if (error != nullptr) {
      *error = "store is not open";
    }
    return false;
  }
  SqliteStatement stmt = read_db_->Prepare(
      "SELECT id, machine_id, session_id, seq, event_type, payload_json, "
      "received_at_ms FROM events ORDER BY received_at_ms DESC, id DESC "
      "LIMIT ?;",
      error);
  if (!stmt) {
    return false;
  }
  stmt.BindInt64(1, limit);
  boost::json::array array;
  int rc = SQLITE_OK;
  while ((rc = stmt.Step()) == SQLITE_ROW) {
    boost::json::object object;
    object["id"] = stmt.ColumnInt64(0);
    object["machine_id"] = stmt.ColumnText(1);
    object["session_id"] = stmt.ColumnText(2);
    object["seq"] = stmt.ColumnInt64(3);
    object["event_type"] = stmt.ColumnText(4);
    object["payload"] = ParseStoredJson(stmt.ColumnText(5));
    object["received_at_ms"] = stmt.ColumnInt64(6);
    array.push_back(std::move(object));
  }
  if (rc != SQLITE_DONE) {
    if (error != nullptr) {
      *error = read_db_->last_error();
    }
    return false;
  }
  *out = std::move(array);
  return true;
}

bool Store::SnapshotTasks(boost::json::value* out, std::string* error) {
  std::lock_guard<std::mutex> lock(read_mutex_);
  if (read_db_ == nullptr) {
    if (error != nullptr) {
      *error = "store is not open";
    }
    return false;
  }
  SqliteStatement stmt = read_db_->Prepare(
      "SELECT id, title, goal, repo, base_ref, branch, "
      "required_capabilities_json, path_scope_json, state, owner_machine, "
      "owner_session, created_at_ms, updated_at_ms FROM tasks "
      "ORDER BY id DESC;",
      error);
  if (!stmt) {
    return false;
  }
  boost::json::array array;
  int rc = SQLITE_OK;
  while ((rc = stmt.Step()) == SQLITE_ROW) {
    boost::json::object object;
    object["id"] = stmt.ColumnInt64(0);
    object["title"] = stmt.ColumnText(1);
    object["goal"] = stmt.ColumnText(2);
    object["repo"] = stmt.ColumnText(3);
    object["base_ref"] = stmt.ColumnText(4);
    object["branch"] = stmt.ColumnText(5);
    object["required_capabilities"] = ParseStoredJson(stmt.ColumnText(6));
    object["path_scope"] = ParseStoredJson(stmt.ColumnText(7));
    object["state"] = stmt.ColumnText(8);
    object["owner_machine"] = stmt.ColumnText(9);
    object["owner_session"] = stmt.ColumnText(10);
    object["created_at_ms"] = stmt.ColumnInt64(11);
    object["updated_at_ms"] = stmt.ColumnInt64(12);
    array.push_back(std::move(object));
  }
  if (rc != SQLITE_DONE) {
    if (error != nullptr) {
      *error = read_db_->last_error();
    }
    return false;
  }
  *out = std::move(array);
  return true;
}

bool Store::SnapshotLeases(boost::json::value* out, std::string* error) {
  std::lock_guard<std::mutex> lock(read_mutex_);
  if (read_db_ == nullptr) {
    if (error != nullptr) {
      *error = "store is not open";
    }
    return false;
  }
  SqliteStatement stmt = read_db_->Prepare(
      "SELECT id, repo, path_glob, holder_machine, holder_session, task_id, "
      "granted_at_ms, expires_at_ms, state FROM leases ORDER BY id DESC;",
      error);
  if (!stmt) {
    return false;
  }
  boost::json::array array;
  int rc = SQLITE_OK;
  while ((rc = stmt.Step()) == SQLITE_ROW) {
    boost::json::object object;
    object["id"] = stmt.ColumnInt64(0);
    object["repo"] = stmt.ColumnText(1);
    object["path_glob"] = stmt.ColumnText(2);
    object["holder_machine"] = stmt.ColumnText(3);
    object["holder_session"] = stmt.ColumnText(4);
    object["task_id"] = stmt.ColumnInt64(5);
    object["granted_at_ms"] = stmt.ColumnInt64(6);
    object["expires_at_ms"] = stmt.ColumnInt64(7);
    object["state"] = stmt.ColumnText(8);
    array.push_back(std::move(object));
  }
  if (rc != SQLITE_DONE) {
    if (error != nullptr) {
      *error = read_db_->last_error();
    }
    return false;
  }
  *out = std::move(array);
  return true;
}

bool Store::SnapshotGates(boost::json::value* out, std::string* error) {
  std::lock_guard<std::mutex> lock(read_mutex_);
  if (read_db_ == nullptr) {
    if (error != nullptr) {
      *error = "store is not open";
    }
    return false;
  }
  SqliteStatement stmt = read_db_->Prepare(
      "SELECT id, task_id, machine_id, session_id, operation_json, "
      "risk_reason, state, decided_by, decided_at_ms, created_at_ms FROM gates "
      "ORDER BY id DESC;",
      error);
  if (!stmt) {
    return false;
  }
  boost::json::array array;
  int rc = SQLITE_OK;
  while ((rc = stmt.Step()) == SQLITE_ROW) {
    boost::json::object object;
    object["id"] = stmt.ColumnInt64(0);
    object["task_id"] = stmt.ColumnInt64(1);
    object["machine_id"] = stmt.ColumnText(2);
    object["session_id"] = stmt.ColumnText(3);
    object["operation"] = ParseStoredJson(stmt.ColumnText(4));
    object["risk_reason"] = stmt.ColumnText(5);
    object["state"] = stmt.ColumnText(6);
    object["decided_by"] = stmt.ColumnText(7);
    if (stmt.IsNull(8)) {
      object["decided_at_ms"] = nullptr;
    } else {
      object["decided_at_ms"] = stmt.ColumnInt64(8);
    }
    object["created_at_ms"] = stmt.ColumnInt64(9);
    array.push_back(std::move(object));
  }
  if (rc != SQLITE_DONE) {
    if (error != nullptr) {
      *error = read_db_->last_error();
    }
    return false;
  }
  *out = std::move(array);
  return true;
}

bool Store::SnapshotCheckpoints(boost::json::value* out, std::string* error) {
  std::lock_guard<std::mutex> lock(read_mutex_);
  if (read_db_ == nullptr) {
    if (error != nullptr) {
      *error = "store is not open";
    }
    return false;
  }
  SqliteStatement stmt = read_db_->Prepare(
      "SELECT id, task_id, source_machine, payload_json, dropped_fields_note, "
      "created_at_ms FROM checkpoints ORDER BY id DESC;",
      error);
  if (!stmt) {
    return false;
  }
  boost::json::array array;
  int rc = SQLITE_OK;
  while ((rc = stmt.Step()) == SQLITE_ROW) {
    boost::json::object object;
    object["id"] = stmt.ColumnInt64(0);
    object["task_id"] = stmt.ColumnInt64(1);
    object["source_machine"] = stmt.ColumnText(2);
    object["payload"] = ParseStoredJson(stmt.ColumnText(3));
    object["dropped_fields_note"] = stmt.ColumnText(4);
    object["created_at_ms"] = stmt.ColumnInt64(5);
    array.push_back(std::move(object));
  }
  if (rc != SQLITE_DONE) {
    if (error != nullptr) {
      *error = read_db_->last_error();
    }
    return false;
  }
  *out = std::move(array);
  return true;
}

}  // namespace agent_hub::hub
