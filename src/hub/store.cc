#include "hub/store.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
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

#include "common/result.h"
#include "common/time.h"

namespace agent_hub::hub {
namespace {

using ErrorCode = boost::system::error_code;

constexpr int kSchemaVersion = 2;
constexpr int kMaxEventSnapshotLimit = 500;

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
CREATE VIRTUAL TABLE IF NOT EXISTS events_fts USING fts5(
  event_type,
  payload_json,
  content='events',
  content_rowid='id',
  tokenize='unicode61'
);
CREATE TRIGGER IF NOT EXISTS events_fts_after_insert AFTER INSERT ON events
BEGIN
  INSERT INTO events_fts(rowid, event_type, payload_json)
  VALUES (new.id, new.event_type, new.payload_json);
END;
CREATE TRIGGER IF NOT EXISTS events_fts_after_delete AFTER DELETE ON events
BEGIN
  INSERT INTO events_fts(events_fts, rowid, event_type, payload_json)
  VALUES ('delete', old.id, old.event_type, old.payload_json);
END;
CREATE TRIGGER IF NOT EXISTS events_fts_after_update AFTER UPDATE ON events
BEGIN
  INSERT INTO events_fts(events_fts, rowid, event_type, payload_json)
  VALUES ('delete', old.id, old.event_type, old.payload_json);
  INSERT INTO events_fts(rowid, event_type, payload_json)
  VALUES (new.id, new.event_type, new.payload_json);
END;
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
PRAGMA user_version = 2;
COMMIT;
)SQL";

constexpr char kMigrationV1ToV2Sql[] = R"SQL(
BEGIN IMMEDIATE;
CREATE VIRTUAL TABLE events_fts USING fts5(
  event_type,
  payload_json,
  content='events',
  content_rowid='id',
  tokenize='unicode61'
);
CREATE TRIGGER events_fts_after_insert AFTER INSERT ON events
BEGIN
  INSERT INTO events_fts(rowid, event_type, payload_json)
  VALUES (new.id, new.event_type, new.payload_json);
END;
CREATE TRIGGER events_fts_after_delete AFTER DELETE ON events
BEGIN
  INSERT INTO events_fts(events_fts, rowid, event_type, payload_json)
  VALUES ('delete', old.id, old.event_type, old.payload_json);
END;
CREATE TRIGGER events_fts_after_update AFTER UPDATE ON events
BEGIN
  INSERT INTO events_fts(events_fts, rowid, event_type, payload_json)
  VALUES ('delete', old.id, old.event_type, old.payload_json);
  INSERT INTO events_fts(rowid, event_type, payload_json)
  VALUES (new.id, new.event_type, new.payload_json);
END;
INSERT INTO events_fts(rowid, event_type, payload_json)
  SELECT id, event_type, payload_json FROM events;
PRAGMA user_version = 2;
COMMIT;
)SQL";

ErrorCode SqlError(int rc) {
  return boost::system::error_code(rc, boost::system::generic_category());
}

ErrorCode ExecOn(sqlite3* db, const char* sql) {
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

SqliteStatement PrepareOn(sqlite3* db, const char* sql, ErrorCode* ec) {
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
  auto parsed = protocol::ParseJson(text);
  if (!parsed.ok()) {
    return boost::json::value();
  }
  return std::move(parsed).TakeValue();
}

bool CheckStep(int rc, int expected, ErrorCode* ec) {
  if (rc == expected) {
    return true;
  }
  if (ec != nullptr) {
    *ec = SqlError(rc);
  }
  return false;
}

template <typename BindFn, typename RowFn>
common::Result<boost::json::value> QueryRows(SqliteConnection* db,
                                             std::string_view sql,
                                             BindFn bind, RowFn map_row) {
  SqliteStatement stmt = db->Prepare(sql);
  if (!stmt) {
    return common::Result<boost::json::value>::Failure(db->last_error());
  }
  bind(stmt);
  boost::json::array rows;
  int rc = SQLITE_OK;
  while ((rc = stmt.Step()) == SQLITE_ROW) {
    rows.push_back(map_row(stmt));
  }
  if (rc != SQLITE_DONE) {
    return common::Result<boost::json::value>::Failure(
        std::string("sqlite query failed: ") + sqlite3_errmsg(db->get()));
  }
  boost::json::value body;
  body = std::move(rows);
  return common::Result<boost::json::value>::Success(std::move(body));
}

// Converts user search text into a safe FTS5 MATCH expression: every
// whitespace-delimited term is quoted, so punctuation cannot inject FTS syntax
// and multiple terms are combined with implicit AND.
std::string BuildFtsQuery(std::string_view text) {
  std::string query;
  std::size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() &&
           std::isspace(static_cast<unsigned char>(text[i])) != 0) {
      ++i;
    }
    const std::size_t start = i;
    while (i < text.size() &&
           std::isspace(static_cast<unsigned char>(text[i])) == 0) {
      ++i;
    }
    if (i == start) {
      continue;
    }
    if (!query.empty()) {
      query.push_back(' ');
    }
    query.push_back('"');
    for (std::size_t j = start; j < i; ++j) {
      if (text[j] == '"') {
        query.push_back('"');
      }
      query.push_back(text[j]);
    }
    query.push_back('"');
  }
  return query;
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
  db_thread_ = std::thread(&Store::DbWorkerLoop, this);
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
  if (db_thread_.joinable()) {
    db_thread_.join();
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
  const char* script = nullptr;
  if (version == 0) {
    script = kSchemaSql;
  } else if (version == 1) {
    script = kMigrationV1ToV2Sql;
  } else {
    if (error != nullptr) {
      *error = "no migration path from schema version " +
               std::to_string(version);
    }
    return false;
  }
  std::string exec_error;
  if (!writer_db_.Exec(script, &exec_error)) {
    if (error != nullptr) {
      *error = "migration failed: " + exec_error;
    }
    return false;
  }
  return true;
}

template <typename T>
void Store::SubmitDb(std::function<common::Result<T>(sqlite3*)> work,
                     std::function<void(common::Result<T>)> complete) {
  auto result = std::make_shared<common::Result<T>>();
  DbOp op;
  op.run = [work = std::move(work), result](sqlite3* db) mutable {
    *result = work(db);
    return ErrorCode();
  };
  op.complete = [result, complete = std::move(complete)](
                    ErrorCode ec) mutable {
    if (complete == nullptr) {
      return;
    }
    if (ec) {
      complete(common::Result<T>::Failure(ec.message()));
      return;
    }
    complete(std::move(*result));
  };
  Enqueue(std::move(op));
}

void Store::SubmitSnapshot(
    std::function<common::Result<boost::json::value>(SqliteConnection*)> query,
    SnapshotCompletion complete) {
  SubmitDb<boost::json::value>(
      [this, query = std::move(query)](sqlite3*) mutable {
        std::lock_guard<std::mutex> lock(read_mutex_);
        if (read_db_ == nullptr) {
          return common::Result<boost::json::value>::Failure(
              "store is not open");
        }
        return query(read_db_.get());
      },
      std::move(complete));
}

void Store::Enqueue(DbOp op) {
  bool queued = false;
  {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (!stop_requested_ && queue_.size() < kMaxPendingDbOps) {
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

void Store::DbWorkerLoop() {
  for (;;) {
    DbOp op;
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
    ErrorCode ec = op.run ? op.run(writer_db_.get()) : ErrorCode();
    if (op.complete) {
      boost::asio::post(*io_,
                        [complete = std::move(op.complete), ec]() mutable {
                          complete(ec);
                        });
    }
  }
}

void Store::UpsertMachine(const protocol::Hello& hello,
                          common::Sha256Digest token_hash,
                          Completion complete) {
  const std::int64_t now_ms = common::NowMillis();
  boost::json::array capabilities;
  for (const std::string& capability : hello.capabilities) {
    capabilities.push_back(boost::json::value(std::string_view(capability)));
  }
  std::string capabilities_json = protocol::SerializeJson(capabilities);
  std::string token_hash_hex = token_hash.ToHex();

  DbOp op;
  op.run = [hello, token_hash_hex = std::move(token_hash_hex),
            capabilities_json = std::move(capabilities_json),
            now_ms](sqlite3* db) mutable -> ErrorCode {
    ErrorCode ec;
    {
      SqliteStatement select_stmt = PrepareOn(
          db, "SELECT revoked, token_hash FROM machines WHERE machine_id = ?;",
          &ec);
      if (!select_stmt) {
        return ec;
      }
      select_stmt.BindText(1, hello.machine_id);
      const int rc = select_stmt.Step();
      if (rc == SQLITE_ROW) {
        const bool revoked = select_stmt.ColumnInt64(0) != 0;
        const std::string existing_token_hash = select_stmt.ColumnText(1);
        // A revoked token stays rejected; rotating the configured token
        // (a different hash) re-enables the machine and clears revocation.
        if (revoked && existing_token_hash == token_hash_hex) {
          return boost::system::errc::make_error_code(
              boost::system::errc::permission_denied);
        }
      } else if (rc != SQLITE_DONE) {
        return SqlError(rc);
      }
    }
    // The preselection above rejects a revoked machine presenting the same
    // token hash. Reaching this upsert means the machine is new, not revoked,
    // or re-provisioned with a rotated token, so revocation is cleared.
    SqliteStatement stmt = PrepareOn(
        db,
        "INSERT INTO machines (machine_id, display_name, os, arch, "
        "worker_version, capabilities_json, token_hash, revoked, first_seen_ms, "
        "last_seen_ms) VALUES (?, ?, ?, ?, ?, ?, ?, 0, ?, ?) "
        "ON CONFLICT(machine_id) DO UPDATE SET display_name = "
        "excluded.display_name, os = excluded.os, arch = excluded.arch, "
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
    stmt.BindText(7, token_hash_hex);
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
  DbOp op;
  op.run = [machine_id = std::move(machine_id),
            seen_ms](sqlite3* db) -> ErrorCode {
    ErrorCode ec;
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

  DbOp op;
  op.run = [machine_id, events = std::move(events), received_at_ms,
            result](sqlite3* db) mutable -> ErrorCode {
    if (events.empty()) {
      return {};
    }
    ErrorCode ec = ExecOn(db, "BEGIN IMMEDIATE;");
    if (ec) {
      return ec;
    }
    std::vector<std::string> touched_sessions;
    auto fail = [&](ErrorCode error) {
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
                    ErrorCode ec) {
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

void Store::SnapshotMachinesAsync(std::int64_t now_ms,
                                  SnapshotCompletion complete) {
  SubmitSnapshot(
      [now_ms](SqliteConnection* db) {
        return QueryRows(
            db,
            "SELECT machine_id, display_name, os, arch, worker_version, "
            "capabilities_json, revoked, first_seen_ms, last_seen_ms "
            "FROM machines ORDER BY machine_id;",
            [](SqliteStatement&) {},
            [now_ms](SqliteStatement& stmt) -> boost::json::value {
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
              return boost::json::value(std::move(object));
            });
      },
      std::move(complete));
}

void Store::SnapshotSessionsAsync(SnapshotCompletion complete) {
  SubmitSnapshot(
      [](SqliteConnection* db) {
        return QueryRows(
            db,
            "SELECT machine_id, session_id, runtime, label, working_dir, "
            "state, last_event_ms, acked_seq FROM sessions "
            "ORDER BY machine_id, session_id;",
            [](SqliteStatement&) {},
            [](SqliteStatement& stmt) -> boost::json::value {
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
              return boost::json::value(std::move(object));
            });
      },
      std::move(complete));
}

void Store::SnapshotEventsAsync(EventQuery query,
                                SnapshotCompletion complete) {
  SubmitSnapshot(
      [query = std::move(query)](SqliteConnection* db) mutable {
        const int limit =
            std::clamp(query.limit, 1, kMaxEventSnapshotLimit);
        const std::string fts_query = BuildFtsQuery(query.search);
        return QueryRows(
            db,
            "SELECT e.id, e.machine_id, e.session_id, e.seq, e.event_type, "
            "e.payload_json, e.received_at_ms FROM events e "
            "WHERE (?1 = '' OR e.machine_id = ?1) "
            "AND (?2 = '' OR e.session_id = ?2) "
            "AND (?3 = 0 OR EXISTS ("
            "SELECT 1 FROM tasks t WHERE t.id = ?3 "
            "AND t.owner_machine = e.machine_id "
            "AND t.owner_session = e.session_id)) "
            "AND (?4 = '' OR e.id IN ("
            "SELECT rowid FROM events_fts WHERE events_fts MATCH ?4)) "
            "ORDER BY e.received_at_ms DESC, e.id DESC LIMIT ?5;",
            [&query, &fts_query, limit](SqliteStatement& stmt) {
              stmt.BindText(1, query.machine_id);
              stmt.BindText(2, query.session_id);
              stmt.BindInt64(3, query.task_id);
              stmt.BindText(4, fts_query);
              stmt.BindInt64(5, limit);
            },
            [](SqliteStatement& stmt) -> boost::json::value {
              boost::json::object object;
              object["id"] = stmt.ColumnInt64(0);
              object["machine_id"] = stmt.ColumnText(1);
              object["session_id"] = stmt.ColumnText(2);
              object["seq"] = stmt.ColumnInt64(3);
              object["event_type"] = stmt.ColumnText(4);
              object["payload"] = ParseStoredJson(stmt.ColumnText(5));
              object["received_at_ms"] = stmt.ColumnInt64(6);
              return boost::json::value(std::move(object));
            });
      },
      std::move(complete));
}

void Store::SnapshotTasksAsync(SnapshotCompletion complete) {
  SubmitSnapshot(
      [](SqliteConnection* db) {
        return QueryRows(
            db,
            "SELECT id, title, goal, repo, base_ref, branch, "
            "required_capabilities_json, path_scope_json, state, owner_machine, "
            "owner_session, created_at_ms, updated_at_ms FROM tasks "
            "ORDER BY id DESC;",
            [](SqliteStatement&) {},
            [](SqliteStatement& stmt) -> boost::json::value {
              boost::json::object object;
              object["id"] = stmt.ColumnInt64(0);
              object["title"] = stmt.ColumnText(1);
              object["goal"] = stmt.ColumnText(2);
              object["repo"] = stmt.ColumnText(3);
              object["base_ref"] = stmt.ColumnText(4);
              object["branch"] = stmt.ColumnText(5);
              object["required_capabilities"] =
                  ParseStoredJson(stmt.ColumnText(6));
              object["path_scope"] = ParseStoredJson(stmt.ColumnText(7));
              object["state"] = stmt.ColumnText(8);
              object["owner_machine"] = stmt.ColumnText(9);
              object["owner_session"] = stmt.ColumnText(10);
              object["created_at_ms"] = stmt.ColumnInt64(11);
              object["updated_at_ms"] = stmt.ColumnInt64(12);
              return boost::json::value(std::move(object));
            });
      },
      std::move(complete));
}

void Store::SnapshotLeasesAsync(SnapshotCompletion complete) {
  SubmitSnapshot(
      [](SqliteConnection* db) {
        return QueryRows(
            db,
            "SELECT id, repo, path_glob, holder_machine, holder_session, "
            "task_id, granted_at_ms, expires_at_ms, state FROM leases "
            "ORDER BY id DESC;",
            [](SqliteStatement&) {},
            [](SqliteStatement& stmt) -> boost::json::value {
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
              return boost::json::value(std::move(object));
            });
      },
      std::move(complete));
}

void Store::SnapshotGatesAsync(SnapshotCompletion complete) {
  SubmitSnapshot(
      [](SqliteConnection* db) {
        return QueryRows(
            db,
            "SELECT id, task_id, machine_id, session_id, operation_json, "
            "risk_reason, state, decided_by, decided_at_ms, created_at_ms "
            "FROM gates ORDER BY id DESC;",
            [](SqliteStatement&) {},
            [](SqliteStatement& stmt) -> boost::json::value {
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
              return boost::json::value(std::move(object));
            });
      },
      std::move(complete));
}

void Store::SnapshotCheckpointsAsync(SnapshotCompletion complete) {
  SubmitSnapshot(
      [](SqliteConnection* db) {
        return QueryRows(
            db,
            "SELECT id, task_id, source_machine, payload_json, "
            "dropped_fields_note, created_at_ms FROM checkpoints "
            "ORDER BY id DESC;",
            [](SqliteStatement&) {},
            [](SqliteStatement& stmt) -> boost::json::value {
              boost::json::object object;
              object["id"] = stmt.ColumnInt64(0);
              object["task_id"] = stmt.ColumnInt64(1);
              object["source_machine"] = stmt.ColumnText(2);
              object["payload"] = ParseStoredJson(stmt.ColumnText(3));
              object["dropped_fields_note"] = stmt.ColumnText(4);
              object["created_at_ms"] = stmt.ColumnInt64(5);
              return boost::json::value(std::move(object));
            });
      },
      std::move(complete));
}

void Store::IsMachineRevokedAsync(std::string machine_id,
                                  common::Sha256Digest token_hash,
                                  BoolCompletion complete) {
  SubmitDb<bool>(
      [this, machine_id = std::move(machine_id),
       token_hash_hex = token_hash.ToHex()](sqlite3*) mutable {
        std::lock_guard<std::mutex> lock(read_mutex_);
        if (read_db_ == nullptr) {
          return common::Result<bool>::Failure("store is not open");
        }
        SqliteStatement stmt = read_db_->Prepare(
            "SELECT revoked, token_hash FROM machines WHERE machine_id = ?;");
        if (!stmt) {
          return common::Result<bool>::Failure(read_db_->last_error());
        }
        stmt.BindText(1, machine_id);
        const int rc = stmt.Step();
        if (rc == SQLITE_ROW) {
          const bool revoked = stmt.ColumnInt64(0) != 0;
          const bool same_token = stmt.ColumnText(1) == token_hash_hex;
          return common::Result<bool>::Success(revoked && same_token);
        }
        if (rc == SQLITE_DONE) {
          return common::Result<bool>::Success(false);
        }
        return common::Result<bool>::Failure(
            std::string("sqlite query failed: ") +
            sqlite3_errmsg(read_db_->get()));
      },
      std::move(complete));
}

void Store::RevokeMachineAsync(std::string machine_id,
                               BoolCompletion complete) {
  SubmitDb<bool>(
      [machine_id = std::move(machine_id)](sqlite3* db) mutable {
        ErrorCode ec;
        SqliteStatement stmt = PrepareOn(
            db, "UPDATE machines SET revoked = 1 WHERE machine_id = ?;", &ec);
        if (!stmt) {
          return common::Result<bool>::Failure(ec.message());
        }
        stmt.BindText(1, machine_id);
        if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
          return common::Result<bool>::Failure(ec.message());
        }
        return common::Result<bool>::Success(sqlite3_changes(db) > 0);
      },
      std::move(complete));
}

}  // namespace agent_hub::hub
