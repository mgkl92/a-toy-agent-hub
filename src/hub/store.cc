#include "hub/store.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/post.hpp>
#include <boost/json.hpp>
#include <boost/system/error_code.hpp>
#include <glog/logging.h>

#include "common/path_glob.h"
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

SqliteStatement PrepareOn(sqlite3* db, std::string_view sql,
                          ErrorCode* ec) {
  sqlite3_stmt* stmt = nullptr;
  const int rc = sqlite3_prepare_v2(
      db, sql.data(), static_cast<int>(sql.size()), &stmt, nullptr);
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

void ReadPayloadString(const boost::json::object& payload,
                       std::string_view key, bool* has_value,
                       std::string* out) {
  const boost::json::value* value = payload.if_contains(key);
  if (value != nullptr && value->is_string()) {
    *has_value = true;
    *out = std::string(value->as_string());
  }
}

// Applies optional session metadata carried by session lifecycle events to
// the session row created on first event. Empty labels clear the label; an
// empty runtime is ignored.
ErrorCode ApplySessionMetadata(sqlite3* db, const std::string& machine_id,
                               const protocol::IncomingEvent& event) {
  if (!event.payload.is_object()) {
    return {};
  }
  const boost::json::object& payload = event.payload.as_object();
  bool has_runtime = false;
  bool has_label = false;
  std::string runtime;
  std::string label;
  if (event.event_type == "session_start") {
    ReadPayloadString(payload, "runtime", &has_runtime, &runtime);
    ReadPayloadString(payload, "label", &has_label, &label);
  } else if (event.event_type == "session_info_changed") {
    ReadPayloadString(payload, "label", &has_label, &label);
  } else {
    return {};
  }
  const bool set_runtime = has_runtime && !runtime.empty();
  if (!set_runtime && !has_label) {
    return {};
  }
  ErrorCode ec;
  SqliteStatement stmt = PrepareOn(
      db,
      "UPDATE sessions SET "
      "runtime = CASE WHEN ?1 THEN ?2 ELSE runtime END, "
      "label = CASE WHEN ?3 THEN ?4 ELSE label END "
      "WHERE machine_id = ?5 AND session_id = ?6;",
      &ec);
  if (!stmt) {
    return ec;
  }
  stmt.BindInt64(1, set_runtime ? 1 : 0);
  stmt.BindText(2, set_runtime ? std::string_view(runtime)
                              : std::string_view());
  stmt.BindInt64(3, has_label ? 1 : 0);
  stmt.BindText(4, has_label ? std::string_view(label) : std::string_view());
  stmt.BindText(5, machine_id);
  stmt.BindText(6, event.session_id);
  if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
    return ec;
  }
  return {};
}

constexpr char kLeaseColumns[] =
    "id, repo, path_glob, holder_machine, holder_session, task_id, "
    "granted_at_ms, expires_at_ms, state";

std::string LeaseSelectSql(std::string_view tail) {
  return "SELECT " + std::string(kLeaseColumns) + " " + std::string(tail);
}

std::string LeaseReturningSql(std::string_view head) {
  return std::string(head) + " RETURNING " + kLeaseColumns + ";";
}

bool TransitionTaskState(sqlite3* db, std::int64_t task_id,
                         std::string_view from_state,
                         std::string_view to_state, std::int64_t now_ms,
                         int* changes, ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "UPDATE tasks SET state = ?, updated_at_ms = ? "
      "WHERE id = ? AND state = ?;",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindText(1, to_state);
  stmt.BindInt64(2, now_ms);
  stmt.BindInt64(3, task_id);
  stmt.BindText(4, from_state);
  if (!CheckStep(stmt.Step(), SQLITE_DONE, ec)) {
    return false;
  }
  if (changes != nullptr) {
    *changes = sqlite3_changes(db);
  }
  return true;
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

std::vector<std::string> ParseStringList(const std::string& text) {
  std::vector<std::string> values;
  const boost::json::value parsed = ParseStoredJson(text);
  if (!parsed.is_array()) {
    return values;
  }
  for (const boost::json::value& item : parsed.get_array()) {
    if (item.is_string()) {
      values.emplace_back(item.as_string());
    }
  }
  return values;
}

boost::json::array StringsToJsonArray(const std::vector<std::string>& values) {
  boost::json::array array;
  for (const std::string& value : values) {
    array.push_back(boost::json::value(std::string_view(value)));
  }
  return array;
}

std::string JoinStrings(const std::vector<std::string>& values) {
  std::string out;
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i > 0) {
      out += ", ";
    }
    out += values[i];
  }
  return out;
}

bool BeginTransaction(sqlite3* db, ErrorCode* ec) {
  *ec = ExecOn(db, "BEGIN IMMEDIATE;");
  return !*ec;
}

bool CommitTransaction(sqlite3* db, ErrorCode* ec) {
  *ec = ExecOn(db, "COMMIT;");
  return !*ec;
}

void RollbackTransaction(sqlite3* db) { ExecOn(db, "ROLLBACK;"); }

template <typename T>
common::Result<T> RollbackDbFailure(sqlite3* db, std::string message) {
  RollbackTransaction(db);
  return common::Result<T>::Failure(std::move(message));
}

template <typename T>
common::Result<T> RollbackBusinessFailure(sqlite3* db, std::string code,
                                          std::string message) {
  RollbackTransaction(db);
  return common::Result<T>::Failure(std::move(code), std::move(message));
}

TaskRecord ReadTaskRow(SqliteStatement& stmt) {
  TaskRecord task;
  task.id = stmt.ColumnInt64(0);
  task.title = stmt.ColumnText(1);
  task.goal = stmt.ColumnText(2);
  task.repo = stmt.ColumnText(3);
  task.base_ref = stmt.ColumnText(4);
  task.branch = stmt.ColumnText(5);
  task.required_capabilities = ParseStringList(stmt.ColumnText(6));
  task.path_scope = ParseStringList(stmt.ColumnText(7));
  task.state = stmt.ColumnText(8);
  task.owner_machine = stmt.ColumnText(9);
  task.owner_session = stmt.ColumnText(10);
  task.created_at_ms = stmt.ColumnInt64(11);
  task.updated_at_ms = stmt.ColumnInt64(12);
  return task;
}

LeaseRecord ReadLeaseRow(SqliteStatement& stmt) {
  LeaseRecord lease;
  lease.id = stmt.ColumnInt64(0);
  lease.repo = stmt.ColumnText(1);
  lease.path_glob = stmt.ColumnText(2);
  lease.holder_machine = stmt.ColumnText(3);
  lease.holder_session = stmt.ColumnText(4);
  lease.task_id = stmt.ColumnInt64(5);
  lease.granted_at_ms = stmt.ColumnInt64(6);
  lease.expires_at_ms = stmt.ColumnInt64(7);
  lease.state = stmt.ColumnText(8);
  return lease;
}

GateRecord ReadGateRow(SqliteStatement& stmt) {
  GateRecord gate;
  gate.id = stmt.ColumnInt64(0);
  gate.task_id = stmt.ColumnInt64(1);
  gate.machine_id = stmt.ColumnText(2);
  gate.session_id = stmt.ColumnText(3);
  gate.operation = ParseStoredJson(stmt.ColumnText(4));
  gate.risk_reason = stmt.ColumnText(5);
  gate.state = stmt.ColumnText(6);
  gate.decided_by = stmt.ColumnText(7);
  if (!stmt.IsNull(8)) {
    gate.decided_at_ms = stmt.ColumnInt64(8);
  }
  gate.created_at_ms = stmt.ColumnInt64(9);
  return gate;
}

CheckpointRecord ReadCheckpointRow(SqliteStatement& stmt) {
  CheckpointRecord checkpoint;
  checkpoint.id = stmt.ColumnInt64(0);
  checkpoint.task_id = stmt.ColumnInt64(1);
  checkpoint.source_machine = stmt.ColumnText(2);
  checkpoint.payload = ParseStoredJson(stmt.ColumnText(3));
  checkpoint.dropped_fields_note = stmt.ColumnText(4);
  checkpoint.created_at_ms = stmt.ColumnInt64(5);
  return checkpoint;
}

bool LoadTaskById(sqlite3* db, std::int64_t task_id, TaskRecord* task,
                  bool* found, ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "SELECT id, title, goal, repo, base_ref, branch, "
      "required_capabilities_json, path_scope_json, state, owner_machine, "
      "owner_session, created_at_ms, updated_at_ms FROM tasks WHERE id = ?;",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindInt64(1, task_id);
  const int rc = stmt.Step();
  if (rc == SQLITE_ROW) {
    *task = ReadTaskRow(stmt);
    *found = true;
    return true;
  }
  if (rc == SQLITE_DONE) {
    *found = false;
    return true;
  }
  *ec = SqlError(rc);
  return false;
}

bool LoadLeaseById(sqlite3* db, std::int64_t lease_id, LeaseRecord* lease,
                   bool* found, ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db, LeaseSelectSql("FROM leases WHERE id = ?;"), ec);
  if (!stmt) {
    return false;
  }
  stmt.BindInt64(1, lease_id);
  const int rc = stmt.Step();
  if (rc == SQLITE_ROW) {
    *lease = ReadLeaseRow(stmt);
    *found = true;
    return true;
  }
  if (rc == SQLITE_DONE) {
    *found = false;
    return true;
  }
  *ec = SqlError(rc);
  return false;
}

bool LoadGateById(sqlite3* db, std::int64_t gate_id, GateRecord* gate,
                  bool* found, ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "SELECT id, task_id, machine_id, session_id, operation_json, "
      "risk_reason, state, decided_by, decided_at_ms, created_at_ms "
      "FROM gates WHERE id = ?;",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindInt64(1, gate_id);
  const int rc = stmt.Step();
  if (rc == SQLITE_ROW) {
    *gate = ReadGateRow(stmt);
    *found = true;
    return true;
  }
  if (rc == SQLITE_DONE) {
    *found = false;
    return true;
  }
  *ec = SqlError(rc);
  return false;
}

bool LoadMachineCapabilities(sqlite3* db, const std::string& machine_id,
                             std::vector<std::string>* capabilities,
                             bool* found, ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db, "SELECT capabilities_json FROM machines WHERE machine_id = ?;",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindText(1, machine_id);
  const int rc = stmt.Step();
  if (rc == SQLITE_ROW) {
    *capabilities = ParseStringList(stmt.ColumnText(0));
    *found = true;
    return true;
  }
  if (rc == SQLITE_DONE) {
    *found = false;
    return true;
  }
  *ec = SqlError(rc);
  return false;
}

bool ReleaseActiveLeasesForTask(sqlite3* db, std::int64_t task_id,
                                std::vector<LeaseRecord>* released,
                                ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      LeaseReturningSql(
          "UPDATE leases SET state = 'released' WHERE task_id = ? AND "
          "state = 'active'"),
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindInt64(1, task_id);
  int rc = SQLITE_OK;
  while ((rc = stmt.Step()) == SQLITE_ROW) {
    released->push_back(ReadLeaseRow(stmt));
  }
  if (rc != SQLITE_DONE) {
    *ec = SqlError(rc);
    return false;
  }
  return true;
}

bool IsTerminalTaskState(std::string_view state) {
  return state == "done" || state == "failed" || state == "cancelled";
}

}  // namespace

boost::json::object TaskToJson(const TaskRecord& task) {
  boost::json::object object;
  object["id"] = task.id;
  object["title"] = task.title;
  object["goal"] = task.goal;
  object["repo"] = task.repo;
  object["base_ref"] = task.base_ref;
  object["branch"] = task.branch;
  object["required_capabilities"] =
      StringsToJsonArray(task.required_capabilities);
  object["path_scope"] = StringsToJsonArray(task.path_scope);
  object["state"] = task.state;
  object["owner_machine"] = task.owner_machine;
  object["owner_session"] = task.owner_session;
  object["created_at_ms"] = task.created_at_ms;
  object["updated_at_ms"] = task.updated_at_ms;
  return object;
}

boost::json::object LeaseToJson(const LeaseRecord& lease) {
  boost::json::object object;
  object["id"] = lease.id;
  object["repo"] = lease.repo;
  object["path_glob"] = lease.path_glob;
  object["holder_machine"] = lease.holder_machine;
  object["holder_session"] = lease.holder_session;
  object["task_id"] = lease.task_id;
  object["granted_at_ms"] = lease.granted_at_ms;
  object["expires_at_ms"] = lease.expires_at_ms;
  object["state"] = lease.state;
  return object;
}

boost::json::object GateToJson(const GateRecord& gate) {
  boost::json::object object;
  object["id"] = gate.id;
  object["task_id"] = gate.task_id;
  object["machine_id"] = gate.machine_id;
  object["session_id"] = gate.session_id;
  object["operation"] = gate.operation;
  object["risk_reason"] = gate.risk_reason;
  object["state"] = gate.state;
  object["decided_by"] = gate.decided_by;
  if (gate.decided_at_ms.has_value()) {
    object["decided_at_ms"] = *gate.decided_at_ms;
  } else {
    object["decided_at_ms"] = nullptr;
  }
  object["created_at_ms"] = gate.created_at_ms;
  return object;
}

boost::json::object CheckpointToJson(const CheckpointRecord& checkpoint) {
  boost::json::object object;
  object["id"] = checkpoint.id;
  object["task_id"] = checkpoint.task_id;
  object["source_machine"] = checkpoint.source_machine;
  object["payload"] = checkpoint.payload;
  object["dropped_fields_note"] = checkpoint.dropped_fields_note;
  object["created_at_ms"] = checkpoint.created_at_ms;
  return object;
}

Store::Store(boost::asio::io_context* io, std::string db_path,
             std::int64_t gate_ttl_ms)
    : io_(io),
      db_path_(std::move(db_path)),
      gate_ttl_ms_(gate_ttl_ms) {}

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

bool Store::Enqueue(DbOp op) {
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
    return true;
  }
  if (op.complete) {
    auto complete = std::move(op.complete);
    boost::asio::post(*io_, [complete = std::move(complete)]() mutable {
      complete(boost::system::errc::make_error_code(
          boost::system::errc::no_buffer_space));
    });
  }
  return false;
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
        if (event.event_type == "session_start" ||
            event.event_type == "session_info_changed") {
          const ErrorCode metadata_ec =
              ApplySessionMetadata(db, machine_id, event);
          if (metadata_ec) {
            return fail(metadata_ec);
          }
        }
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

bool Store::RecordGitAuditEventAsync(
    std::string repo, std::int64_t seq, std::string event_type,
    boost::json::value payload,
    std::function<void(ErrorCode, GitAuditEventResult)> complete) {
  const std::int64_t received_at_ms = common::NowMillis();
  auto result = std::make_shared<GitAuditEventResult>();
  DbOp op;
  op.run = [repo = std::move(repo), seq, event_type = std::move(event_type),
            payload = std::move(payload), received_at_ms,
            result](sqlite3* db) mutable -> ErrorCode {
    ErrorCode ec = ExecOn(db, "BEGIN IMMEDIATE;");
    if (ec) {
      return ec;
    }
    auto fail = [&](ErrorCode error) {
      ExecOn(db, "ROLLBACK;");
      result->inserted = false;
      result->event = AcceptedEvent{};
      return error;
    };
    const std::string machine_id(kGitHookSyntheticMachine);
    {
      SqliteStatement machine_stmt = PrepareOn(
          db,
          "INSERT OR IGNORE INTO machines (machine_id, display_name, os, arch, "
          "worker_version, capabilities_json, token_hash, revoked, "
          "first_seen_ms, last_seen_ms) VALUES (?, 'Hub git hooks', "
          "'hub', '', '', '[]', '', 0, 0, 0);",
          &ec);
      if (!machine_stmt) {
        return fail(ec);
      }
      machine_stmt.BindText(1, machine_id);
      if (!CheckStep(machine_stmt.Step(), SQLITE_DONE, &ec)) {
        return fail(ec);
      }
    }
    const std::string session_id = "git:" + repo;
    {
      SqliteStatement session_stmt = PrepareOn(
          db,
          "INSERT INTO sessions (machine_id, session_id, runtime, label, "
          "working_dir, state, last_event_ms, acked_seq) VALUES (?, ?, "
          "'git', ?, '', '', NULL, 0) ON CONFLICT(machine_id, session_id) "
          "DO NOTHING;",
          &ec);
      if (!session_stmt) {
        return fail(ec);
      }
      session_stmt.BindText(1, machine_id);
      session_stmt.BindText(2, session_id);
      session_stmt.BindText(3, repo);
      if (!CheckStep(session_stmt.Step(), SQLITE_DONE, &ec)) {
        return fail(ec);
      }
    }
    const std::string payload_json = protocol::SerializeJson(payload);
    int insert_rc = SQLITE_OK;
    {
      SqliteStatement event_stmt = PrepareOn(
          db,
          "INSERT OR IGNORE INTO events (machine_id, session_id, seq, "
          "event_type, payload_json, received_at_ms) "
          "VALUES (?, ?, ?, ?, ?, ?);",
          &ec);
      if (!event_stmt) {
        return fail(ec);
      }
      event_stmt.BindText(1, machine_id);
      event_stmt.BindText(2, session_id);
      event_stmt.BindInt64(3, seq);
      event_stmt.BindText(4, event_type);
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
      accepted.session_id = session_id;
      accepted.seq = seq;
      accepted.event_type = event_type;
      accepted.payload = std::move(payload);
      accepted.received_at_ms = received_at_ms;
      result->inserted = true;
      result->event = std::move(accepted);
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
      update_stmt.BindInt64(2, seq);
      update_stmt.BindText(3, machine_id);
      update_stmt.BindText(4, session_id);
      if (!CheckStep(update_stmt.Step(), SQLITE_DONE, &ec)) {
        return fail(ec);
      }
    }
    ec = ExecOn(db, "COMMIT;");
    if (ec) {
      return fail(ec);
    }
    return {};
  };
  op.complete = [complete = std::move(complete), result](ErrorCode ec) mutable {
    if (ec) {
      complete(ec, GitAuditEventResult{});
    } else {
      complete(ec, std::move(*result));
    }
  };
  return Enqueue(std::move(op));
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
            LeaseSelectSql("FROM leases ORDER BY id DESC;"),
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
              return boost::json::value(
                  CheckpointToJson(ReadCheckpointRow(stmt)));
            });
      },
      std::move(complete));
}

void Store::PrepareCheckpointExportAsync(
    std::int64_t task_id,
    ResultCompletion<CheckpointExportSource> complete) {
  SubmitDb<CheckpointExportSource>(
      [task_id](sqlite3* db) -> common::Result<CheckpointExportSource> {
        ErrorCode ec;
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, task_id, &task, &found, &ec)) {
          return common::Result<CheckpointExportSource>::Failure(
              ec.message());
        }
        if (!found) {
          return common::Result<CheckpointExportSource>::Failure(
              "task_not_found", "task not found");
        }
        if (task.owner_machine.empty() || task.owner_session.empty()) {
          return common::Result<CheckpointExportSource>::Failure(
              "session_unavailable", "task has no owning session");
        }
        SqliteStatement stmt = PrepareOn(
            db,
            "SELECT seq, event_type, payload_json FROM events "
            "WHERE machine_id = ? AND session_id = ? "
            "ORDER BY seq ASC, id ASC;",
            &ec);
        if (!stmt) {
          return common::Result<CheckpointExportSource>::Failure(
              ec.message());
        }
        stmt.BindText(1, task.owner_machine);
        stmt.BindText(2, task.owner_session);
        CheckpointExportSource source;
        source.task_id = task_id;
        source.machine_id = task.owner_machine;
        source.session_id = task.owner_session;
        int rc = SQLITE_OK;
        while ((rc = stmt.Step()) == SQLITE_ROW) {
          protocol::CheckpointEvent event;
          event.seq = stmt.ColumnInt64(0);
          event.event_type = stmt.ColumnText(1);
          event.payload = ParseStoredJson(stmt.ColumnText(2));
          source.events.push_back(std::move(event));
        }
        if (rc != SQLITE_DONE) {
          return common::Result<CheckpointExportSource>::Failure(
              SqlError(rc).message());
        }
        return common::Result<CheckpointExportSource>::Success(
            std::move(source));
      },
      std::move(complete));
}

void Store::CreateCheckpointAsync(NewCheckpoint checkpoint,
                                  ResultCompletion<CheckpointRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<CheckpointRecord>(
      [checkpoint = std::move(checkpoint), now_ms](sqlite3* db) mutable
          -> common::Result<CheckpointRecord> {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<CheckpointRecord>::Failure(ec.message());
        }
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, checkpoint.task_id, &task, &found, &ec)) {
          return RollbackDbFailure<CheckpointRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<CheckpointRecord>(
              db, "task_not_found", "task not found");
        }
        const std::string payload_json =
            protocol::SerializeJson(boost::json::value(checkpoint.payload));
        SqliteStatement stmt = PrepareOn(
            db,
            "INSERT INTO checkpoints (task_id, source_machine, payload_json, "
            "dropped_fields_note, created_at_ms) VALUES (?, ?, ?, ?, ?);",
            &ec);
        if (!stmt) {
          return RollbackDbFailure<CheckpointRecord>(db, ec.message());
        }
        stmt.BindInt64(1, checkpoint.task_id);
        stmt.BindText(2, checkpoint.source_machine);
        stmt.BindText(3, payload_json);
        stmt.BindText(4, checkpoint.dropped_fields_note);
        stmt.BindInt64(5, now_ms);
        if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<CheckpointRecord>(db, ec.message());
        }
        CheckpointRecord created;
        created.id = sqlite3_last_insert_rowid(db);
        created.task_id = checkpoint.task_id;
        created.source_machine = std::move(checkpoint.source_machine);
        created.payload = boost::json::value(std::move(checkpoint.payload));
        created.dropped_fields_note =
            std::move(checkpoint.dropped_fields_note);
        created.created_at_ms = now_ms;
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<CheckpointRecord>(db, ec.message());
        }
        return common::Result<CheckpointRecord>::Success(
            std::move(created));
      },
      std::move(complete));
}

void Store::GetCheckpointAsync(
    std::int64_t checkpoint_id,
    ResultCompletion<CheckpointRecord> complete) {
  SubmitDb<CheckpointRecord>(
      [checkpoint_id](sqlite3* db) -> common::Result<CheckpointRecord> {
        ErrorCode ec;
        SqliteStatement stmt = PrepareOn(
            db,
            "SELECT id, task_id, source_machine, payload_json, "
            "dropped_fields_note, created_at_ms FROM checkpoints "
            "WHERE id = ?;",
            &ec);
        if (!stmt) {
          return common::Result<CheckpointRecord>::Failure(ec.message());
        }
        stmt.BindInt64(1, checkpoint_id);
        const int rc = stmt.Step();
        if (rc == SQLITE_ROW) {
          return common::Result<CheckpointRecord>::Success(
              ReadCheckpointRow(stmt));
        }
        if (rc == SQLITE_DONE) {
          return common::Result<CheckpointRecord>::Failure(
              "checkpoint_not_found", "checkpoint not found");
        }
        return common::Result<CheckpointRecord>::Failure(
            SqlError(rc).message());
      },
      std::move(complete));
}

void Store::CreateTaskAsync(NewTask task,
                            ResultCompletion<TaskRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<TaskRecord>(
      [task = std::move(task), now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<TaskRecord>::Failure(ec.message());
        }
        const std::string capabilities_json = protocol::SerializeJson(
            boost::json::value(StringsToJsonArray(task.required_capabilities)));
        const std::string path_scope_json = protocol::SerializeJson(
            boost::json::value(StringsToJsonArray(task.path_scope)));
        SqliteStatement stmt = PrepareOn(
            db,
            "INSERT INTO tasks (title, goal, repo, base_ref, "
            "required_capabilities_json, path_scope_json, state, "
            "created_at_ms, updated_at_ms) "
            "VALUES (?, ?, ?, ?, ?, ?, 'pending', ?, ?);",
            &ec);
        if (!stmt) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        stmt.BindText(1, task.title);
        stmt.BindText(2, task.goal);
        stmt.BindText(3, task.repo);
        stmt.BindText(4, task.base_ref);
        stmt.BindText(5, capabilities_json);
        stmt.BindText(6, path_scope_json);
        stmt.BindInt64(7, now_ms);
        stmt.BindInt64(8, now_ms);
        if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        const std::int64_t task_id = sqlite3_last_insert_rowid(db);
        TaskRecord created;
        bool found = false;
        if (!LoadTaskById(db, task_id, &created, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<TaskRecord>(db, "inserted task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        return common::Result<TaskRecord>::Success(std::move(created));
      },
      std::move(complete));
}

void Store::ClaimTaskAsync(std::string machine_id,
                           protocol::TaskClaimRequest request,
                           ResultCompletion<TaskRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<TaskRecord>(
      [machine_id = std::move(machine_id), request = std::move(request),
       now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<TaskRecord>::Failure(ec.message());
        }
        std::vector<std::string> machine_capabilities;
        bool machine_found = false;
        auto load_machine = [&]() -> bool {
          return LoadMachineCapabilities(db, machine_id,
                                         &machine_capabilities, &machine_found,
                                         &ec);
        };
        auto find_missing_capabilities =
            [&](const TaskRecord& candidate) {
              std::vector<std::string> missing;
              for (const std::string& required :
                   candidate.required_capabilities) {
                if (std::find(machine_capabilities.begin(),
                              machine_capabilities.end(),
                              required) == machine_capabilities.end()) {
                  missing.push_back(required);
                }
              }
              return missing;
            };
        auto find_own_lease_conflict =
            [&](const TaskRecord& candidate)
            -> common::Result<std::optional<LeaseRecord>> {
          SqliteStatement leases_stmt = PrepareOn(
              db,
              LeaseSelectSql(
                  "FROM leases WHERE holder_machine = ? AND repo = ? "
                  "AND state = 'active' AND expires_at_ms > ?;"),
              &ec);
          if (!leases_stmt) {
            return common::Result<std::optional<LeaseRecord>>::Failure(
                ec.message());
          }
          leases_stmt.BindText(1, machine_id);
          leases_stmt.BindText(2, candidate.repo);
          leases_stmt.BindInt64(3, now_ms);
          int rc = SQLITE_OK;
          while ((rc = leases_stmt.Step()) == SQLITE_ROW) {
            const LeaseRecord lease = ReadLeaseRow(leases_stmt);
            for (const std::string& scope : candidate.path_scope) {
              if (common::PathGlobsOverlap(scope, lease.path_glob)) {
                return common::Result<std::optional<LeaseRecord>>::Success(
                    lease);
              }
            }
          }
          if (rc != SQLITE_DONE) {
            return common::Result<std::optional<LeaseRecord>>::Failure(
                SqlError(rc).message());
          }
          return common::Result<std::optional<LeaseRecord>>::Success(
              std::nullopt);
        };
        struct EligibilityFailure {
          std::string code;
          std::string message;
        };
        auto evaluate_candidate =
            [&](const TaskRecord& candidate, bool require_repo,
                EligibilityFailure* failure) -> common::Result<bool> {
          const std::vector<std::string> missing =
              find_missing_capabilities(candidate);
          if (!missing.empty()) {
            failure->code = "capability_missing";
            failure->message =
                "worker lacks required capabilities: " + JoinStrings(missing);
            return common::Result<bool>::Success(false);
          }
          if (require_repo) {
            const std::string repo_capability = "repo:" + candidate.repo;
            if (std::find(machine_capabilities.begin(),
                          machine_capabilities.end(),
                          repo_capability) == machine_capabilities.end()) {
              failure->code = "repo_unavailable";
              failure->message =
                  "worker has no configured repository capability: " +
                  repo_capability;
              return common::Result<bool>::Success(false);
            }
          }
          auto conflict_result = find_own_lease_conflict(candidate);
          if (!conflict_result.ok()) {
            return common::Result<bool>::Failure(conflict_result.error());
          }
          if (conflict_result.value().has_value()) {
            const LeaseRecord& conflict = conflict_result.value().value();
            failure->code = "lease_conflict";
            failure->message = "worker holds conflicting lease " +
                               std::to_string(conflict.id) + " for " +
                               conflict.path_glob;
            return common::Result<bool>::Success(false);
          }
          return common::Result<bool>::Success(true);
        };

        TaskRecord task;
        bool found = false;
        if (request.task_id > 0) {
          if (!LoadTaskById(db, request.task_id, &task, &found, &ec)) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
          if (!found) {
            return RollbackBusinessFailure<TaskRecord>(
                db, "task_not_found", "task not found");
          }
          if (task.state != "pending") {
            if (task.state == "claimed" || task.state == "running" ||
                task.state == "waiting_gate") {
              return RollbackBusinessFailure<TaskRecord>(
                  db, "task_conflict", "task is already claimed");
            }
            return RollbackBusinessFailure<TaskRecord>(
                db, "invalid_state", "task is " + task.state);
          }
          if (!load_machine()) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
          if (!machine_found) {
            return RollbackBusinessFailure<TaskRecord>(
                db, "not_registered", "machine is not registered");
          }
          EligibilityFailure failure;
          auto eligible = evaluate_candidate(task, false, &failure);
          if (!eligible.ok()) {
            return RollbackDbFailure<TaskRecord>(db, eligible.error());
          }
          if (!eligible.value()) {
            return RollbackBusinessFailure<TaskRecord>(
                db, failure.code, failure.message);
          }
        } else {
          if (!load_machine()) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
          if (!machine_found) {
            return RollbackBusinessFailure<TaskRecord>(
                db, "not_registered", "machine is not registered");
          }
          std::vector<std::int64_t> candidates;
          {
            SqliteStatement stmt = PrepareOn(
                db,
                "SELECT id FROM tasks WHERE state = 'pending' "
                "ORDER BY id ASC;",
                &ec);
            if (!stmt) {
              return RollbackDbFailure<TaskRecord>(db, ec.message());
            }
            int rc = SQLITE_OK;
            while ((rc = stmt.Step()) == SQLITE_ROW) {
              candidates.push_back(stmt.ColumnInt64(0));
            }
            if (rc != SQLITE_DONE) {
              ec = SqlError(rc);
              return RollbackDbFailure<TaskRecord>(db, ec.message());
            }
          }
          if (candidates.empty()) {
            return RollbackBusinessFailure<TaskRecord>(
                db, "no_pending_task", "no pending task");
          }
          for (const std::int64_t candidate_id : candidates) {
            TaskRecord candidate;
            bool candidate_found = false;
            if (!LoadTaskById(db, candidate_id, &candidate, &candidate_found,
                              &ec)) {
              return RollbackDbFailure<TaskRecord>(db, ec.message());
            }
            if (!candidate_found) {
              continue;
            }
            EligibilityFailure failure;
            auto eligible = evaluate_candidate(candidate, true, &failure);
            if (!eligible.ok()) {
              return RollbackDbFailure<TaskRecord>(db, eligible.error());
            }
            if (!eligible.value()) {
              continue;
            }
            task = std::move(candidate);
            found = true;
            break;
          }
          if (!found) {
            return RollbackBusinessFailure<TaskRecord>(
                db, "no_pending_task", "no eligible pending task");
          }
        }

        const std::string branch =
            "agent/" + machine_id + "-" + std::to_string(task.id);
        SqliteStatement update_stmt = PrepareOn(
            db,
            "UPDATE tasks SET state = 'claimed', owner_machine = ?, "
            "owner_session = ?, branch = ?, updated_at_ms = ? "
            "WHERE id = ? AND state = 'pending';",
            &ec);
        if (!update_stmt) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        update_stmt.BindText(1, machine_id);
        update_stmt.BindText(2, request.session_id);
        update_stmt.BindText(3, branch);
        update_stmt.BindInt64(4, now_ms);
        update_stmt.BindInt64(5, task.id);
        if (!CheckStep(update_stmt.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (sqlite3_changes(db) != 1) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "task_conflict", "task was claimed concurrently");
        }
        TaskRecord claimed;
        if (!LoadTaskById(db, task.id, &claimed, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<TaskRecord>(db, "claimed task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        return common::Result<TaskRecord>::Success(std::move(claimed));
      },
      std::move(complete));
}

void Store::UpdateTaskStateAsync(
    std::string machine_id, protocol::TaskUpdateRequest request,
    ResultCompletion<TaskUpdateResult> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<TaskUpdateResult>(
      [machine_id = std::move(machine_id), request = std::move(request),
       now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<TaskUpdateResult>::Failure(ec.message());
        }
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, request.task_id, &task, &found, &ec)) {
          return RollbackDbFailure<TaskUpdateResult>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<TaskUpdateResult>(
              db, "task_not_found", "task not found");
        }
        if (task.owner_machine != machine_id) {
          return RollbackBusinessFailure<TaskUpdateResult>(
              db, "task_not_owned", "task is owned by another machine");
        }

        if (request.state == "running") {
          if (task.state != "claimed") {
            return RollbackBusinessFailure<TaskUpdateResult>(
                db, "invalid_state",
                "cannot transition task from " + task.state + " to running");
          }
          const std::string owner_session =
              request.session_id.empty() ? task.owner_session
                                         : request.session_id;
          SqliteStatement stmt = PrepareOn(
              db,
              "UPDATE tasks SET state = 'running', owner_session = ?, "
              "updated_at_ms = ? WHERE id = ? AND state = 'claimed';",
              &ec);
          if (!stmt) {
            return RollbackDbFailure<TaskUpdateResult>(db, ec.message());
          }
          stmt.BindText(1, owner_session);
          stmt.BindInt64(2, now_ms);
          stmt.BindInt64(3, task.id);
          if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<TaskUpdateResult>(db, ec.message());
          }
          if (sqlite3_changes(db) != 1) {
            return RollbackBusinessFailure<TaskUpdateResult>(
                db, "invalid_state", "task state changed");
          }
          TaskRecord updated;
          if (!LoadTaskById(db, task.id, &updated, &found, &ec)) {
            return RollbackDbFailure<TaskUpdateResult>(db, ec.message());
          }
          if (!found) {
            return RollbackDbFailure<TaskUpdateResult>(
                db, "updated task not found");
          }
          if (!CommitTransaction(db, &ec)) {
            return RollbackDbFailure<TaskUpdateResult>(db, ec.message());
          }
          TaskUpdateResult result;
          result.task = std::move(updated);
          return common::Result<TaskUpdateResult>::Success(std::move(result));
        }

        if (request.state != "done" && request.state != "failed") {
          return RollbackBusinessFailure<TaskUpdateResult>(
              db, "invalid_state",
              "unsupported task state: " + request.state);
        }
        const bool allowed =
            (request.state == "done" && task.state == "running") ||
            (request.state == "failed" &&
             (task.state == "claimed" || task.state == "running"));
        if (!allowed) {
          return RollbackBusinessFailure<TaskUpdateResult>(
              db, "invalid_state",
              "cannot transition task from " + task.state + " to " +
                  request.state);
        }
        int changes = 0;
        if (!TransitionTaskState(db, task.id, task.state, request.state,
                                 now_ms, &changes, &ec)) {
          return RollbackDbFailure<TaskUpdateResult>(db, ec.message());
        }
        if (changes != 1) {
          return RollbackBusinessFailure<TaskUpdateResult>(
              db, "invalid_state", "task state changed");
        }
        TaskUpdateResult result;
        if (!ReleaseActiveLeasesForTask(db, task.id, &result.released_leases,
                                        &ec)) {
          return RollbackDbFailure<TaskUpdateResult>(db, ec.message());
        }
        if (!LoadTaskById(db, task.id, &result.task, &found, &ec)) {
          return RollbackDbFailure<TaskUpdateResult>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<TaskUpdateResult>(db,
                                                     "updated task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<TaskUpdateResult>(db, ec.message());
        }
        return common::Result<TaskUpdateResult>::Success(std::move(result));
      },
      std::move(complete));
}

void Store::CancelTaskAsync(std::int64_t task_id,
                            ResultCompletion<TaskCancelResult> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<TaskCancelResult>(
      [task_id, now_ms](sqlite3* db) {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<TaskCancelResult>::Failure(ec.message());
        }
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, task_id, &task, &found, &ec)) {
          return RollbackDbFailure<TaskCancelResult>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<TaskCancelResult>(
              db, "task_not_found", "task not found");
        }
        if (IsTerminalTaskState(task.state)) {
          return RollbackBusinessFailure<TaskCancelResult>(
              db, "invalid_state", "task is already " + task.state);
        }
        SqliteStatement update_stmt = PrepareOn(
            db,
            "UPDATE tasks SET state = 'cancelled', updated_at_ms = ? "
            "WHERE id = ?;",
            &ec);
        if (!update_stmt) {
          return RollbackDbFailure<TaskCancelResult>(db, ec.message());
        }
        update_stmt.BindInt64(1, now_ms);
        update_stmt.BindInt64(2, task_id);
        if (!CheckStep(update_stmt.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<TaskCancelResult>(db, ec.message());
        }
        if (sqlite3_changes(db) != 1) {
          return RollbackBusinessFailure<TaskCancelResult>(
              db, "invalid_state", "task state changed");
        }
        TaskCancelResult result;
        if (!ReleaseActiveLeasesForTask(db, task_id, &result.released_leases,
                                        &ec)) {
          return RollbackDbFailure<TaskCancelResult>(db, ec.message());
        }
        {
          SqliteStatement gates_stmt = PrepareOn(
              db,
              "UPDATE gates SET state = 'denied', decided_by = "
              "'task_cancelled', decided_at_ms = ? WHERE task_id = ? AND "
              "state = 'pending' RETURNING id, task_id, machine_id, "
              "session_id, operation_json, risk_reason, state, decided_by, "
              "decided_at_ms, created_at_ms;",
              &ec);
          if (!gates_stmt) {
            return RollbackDbFailure<TaskCancelResult>(db, ec.message());
          }
          gates_stmt.BindInt64(1, now_ms);
          gates_stmt.BindInt64(2, task_id);
          int rc = SQLITE_OK;
          while ((rc = gates_stmt.Step()) == SQLITE_ROW) {
            result.denied_gates.push_back(ReadGateRow(gates_stmt));
          }
          if (rc != SQLITE_DONE) {
            ec = SqlError(rc);
            return RollbackDbFailure<TaskCancelResult>(db, ec.message());
          }
        }
        if (!LoadTaskById(db, task_id, &result.task, &found, &ec)) {
          return RollbackDbFailure<TaskCancelResult>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<TaskCancelResult>(
              db, "cancelled task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<TaskCancelResult>(db, ec.message());
        }
        return common::Result<TaskCancelResult>::Success(std::move(result));
      },
      std::move(complete));
}

void Store::AcquireLeaseAsync(std::string machine_id,
                              protocol::LeaseAcquireRequest request,
                              ResultCompletion<LeaseRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<LeaseRecord>(
      [machine_id = std::move(machine_id), request = std::move(request),
       now_ms](sqlite3* db) mutable {
        if (request.ttl_ms < 1 || request.ttl_ms > kMaxLeaseTtlMs) {
          return common::Result<LeaseRecord>::Failure("invalid_lease",
                                                      "ttl_ms out of range");
        }
        std::string glob_error;
        if (!common::ValidatePathGlob(request.path_glob, &glob_error)) {
          return common::Result<LeaseRecord>::Failure("invalid_path_glob",
                                                      glob_error);
        }
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<LeaseRecord>::Failure(ec.message());
        }
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, request.task_id, &task, &found, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<LeaseRecord>(db, "task_not_found",
                                                      "task not found");
        }
        if (task.owner_machine != machine_id) {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "task_not_owned", "task is owned by another machine");
        }
        if (task.state != "claimed" && task.state != "running") {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "invalid_state", "task is " + task.state);
        }
        if (task.repo != request.repo) {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "invalid_lease", "lease repo does not match task repo");
        }
        {
          SqliteStatement leases_stmt = PrepareOn(
              db,
              LeaseSelectSql(
                  "FROM leases WHERE repo = ? AND state = 'active' "
                  "AND expires_at_ms > ?;"),
              &ec);
          if (!leases_stmt) {
            return RollbackDbFailure<LeaseRecord>(db, ec.message());
          }
          leases_stmt.BindText(1, request.repo);
          leases_stmt.BindInt64(2, now_ms);
          int rc = SQLITE_OK;
          while ((rc = leases_stmt.Step()) == SQLITE_ROW) {
            const LeaseRecord lease = ReadLeaseRow(leases_stmt);
            if (common::PathGlobsOverlap(lease.path_glob,
                                         request.path_glob)) {
              return RollbackBusinessFailure<LeaseRecord>(
                  db, "lease_conflict",
                  "path glob overlaps lease " + std::to_string(lease.id) +
                      " for " + lease.path_glob);
            }
          }
          if (rc != SQLITE_DONE) {
            ec = SqlError(rc);
            return RollbackDbFailure<LeaseRecord>(db, ec.message());
          }
        }
        const std::string holder_session =
            request.session_id.empty() ? task.owner_session
                                       : request.session_id;
        SqliteStatement insert_stmt = PrepareOn(
            db,
            "INSERT INTO leases (repo, path_glob, holder_machine, "
            "holder_session, task_id, granted_at_ms, expires_at_ms, state) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, 'active');",
            &ec);
        if (!insert_stmt) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        insert_stmt.BindText(1, request.repo);
        insert_stmt.BindText(2, request.path_glob);
        insert_stmt.BindText(3, machine_id);
        insert_stmt.BindText(4, holder_session);
        insert_stmt.BindInt64(5, task.id);
        insert_stmt.BindInt64(6, now_ms);
        insert_stmt.BindInt64(7, now_ms + request.ttl_ms);
        if (!CheckStep(insert_stmt.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        const std::int64_t lease_id = sqlite3_last_insert_rowid(db);
        LeaseRecord lease;
        if (!LoadLeaseById(db, lease_id, &lease, &found, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<LeaseRecord>(db,
                                                "inserted lease not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        return common::Result<LeaseRecord>::Success(std::move(lease));
      },
      std::move(complete));
}

void Store::RenewLeaseAsync(std::string machine_id,
                            protocol::LeaseRenewRequest request,
                            ResultCompletion<LeaseRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<LeaseRecord>(
      [machine_id = std::move(machine_id), request = std::move(request),
       now_ms](sqlite3* db) mutable {
        if (request.ttl_ms < 1 || request.ttl_ms > kMaxLeaseTtlMs) {
          return common::Result<LeaseRecord>::Failure("invalid_lease",
                                                      "ttl_ms out of range");
        }
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<LeaseRecord>::Failure(ec.message());
        }
        LeaseRecord lease;
        bool found = false;
        if (!LoadLeaseById(db, request.lease_id, &lease, &found, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<LeaseRecord>(db,
                                                      "lease_not_found",
                                                      "lease not found");
        }
        if (lease.holder_machine != machine_id) {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "lease_not_held", "lease is held by another machine");
        }
        if (lease.state != "active" || lease.expires_at_ms <= now_ms) {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "lease_not_held", "lease is no longer active");
        }
        SqliteStatement stmt = PrepareOn(
            db,
            "UPDATE leases SET expires_at_ms = ? WHERE id = ? AND "
            "state = 'active';",
            &ec);
        if (!stmt) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        stmt.BindInt64(1, now_ms + request.ttl_ms);
        stmt.BindInt64(2, lease.id);
        if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        if (sqlite3_changes(db) != 1) {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "lease_not_held", "lease is no longer active");
        }
        if (!LoadLeaseById(db, lease.id, &lease, &found, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<LeaseRecord>(db, "renewed lease not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        return common::Result<LeaseRecord>::Success(std::move(lease));
      },
      std::move(complete));
}

void Store::ReleaseLeaseAsync(std::string machine_id,
                              protocol::LeaseReleaseRequest request,
                              ResultCompletion<LeaseRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<LeaseRecord>(
      [machine_id = std::move(machine_id), request = std::move(request),
       now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<LeaseRecord>::Failure(ec.message());
        }
        LeaseRecord lease;
        bool found = false;
        if (!LoadLeaseById(db, request.lease_id, &lease, &found, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<LeaseRecord>(db,
                                                      "lease_not_found",
                                                      "lease not found");
        }
        if (lease.holder_machine != machine_id) {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "lease_not_held", "lease is held by another machine");
        }
        if (lease.state != "active" || lease.expires_at_ms <= now_ms) {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "lease_not_held", "lease is no longer active");
        }
        SqliteStatement stmt = PrepareOn(
            db,
            "UPDATE leases SET state = 'released' WHERE id = ? AND "
            "state = 'active';",
            &ec);
        if (!stmt) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        stmt.BindInt64(1, lease.id);
        if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        if (sqlite3_changes(db) != 1) {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "lease_not_held", "lease is no longer active");
        }
        if (!LoadLeaseById(db, lease.id, &lease, &found, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<LeaseRecord>(db,
                                                "released lease not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        return common::Result<LeaseRecord>::Success(std::move(lease));
      },
      std::move(complete));
}

void Store::RevokeLeaseAsync(std::int64_t lease_id,
                             ResultCompletion<LeaseRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<LeaseRecord>(
      [lease_id, now_ms](sqlite3* db) {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<LeaseRecord>::Failure(ec.message());
        }
        LeaseRecord lease;
        bool found = false;
        if (!LoadLeaseById(db, lease_id, &lease, &found, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "lease_not_found", "lease not found");
        }
        if (lease.state != "active") {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "invalid_state", "lease is already " + lease.state);
        }
        const char* next_state =
            lease.expires_at_ms <= now_ms ? "expired" : "revoked";
        SqliteStatement stmt = PrepareOn(
            db,
            "UPDATE leases SET state = ? WHERE id = ? AND state = 'active';",
            &ec);
        if (!stmt) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        stmt.BindText(1, next_state);
        stmt.BindInt64(2, lease_id);
        if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        if (sqlite3_changes(db) != 1) {
          return RollbackBusinessFailure<LeaseRecord>(
              db, "invalid_state", "lease state changed");
        }
        if (!LoadLeaseById(db, lease_id, &lease, &found, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<LeaseRecord>(db,
                                                "updated lease not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<LeaseRecord>(db, ec.message());
        }
        return common::Result<LeaseRecord>::Success(std::move(lease));
      },
      std::move(complete));
}

void Store::ReleaseLeasesForMachineAsync(
    std::string machine_id,
    ResultCompletion<LeaseReleaseResult> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<LeaseReleaseResult>(
      [machine_id = std::move(machine_id), now_ms](sqlite3* db) {
        ErrorCode ec;
        SqliteStatement stmt = PrepareOn(
            db,
            LeaseReturningSql(
                "UPDATE leases SET state = 'released' "
                "WHERE holder_machine = ? AND state = 'active' "
                "AND expires_at_ms > ?"),
            &ec);
        if (!stmt) {
          return common::Result<LeaseReleaseResult>::Failure(ec.message());
        }
        stmt.BindText(1, machine_id);
        stmt.BindInt64(2, now_ms);
        LeaseReleaseResult result;
        int rc = SQLITE_OK;
        while ((rc = stmt.Step()) == SQLITE_ROW) {
          result.released_leases.push_back(ReadLeaseRow(stmt));
        }
        if (rc != SQLITE_DONE) {
          return common::Result<LeaseReleaseResult>::Failure(
              SqlError(rc).message());
        }
        return common::Result<LeaseReleaseResult>::Success(std::move(result));
      },
      std::move(complete));
}

void Store::RequestGateAsync(std::string machine_id,
                             protocol::GateRequest request,
                             ResultCompletion<GatePendingResult> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<GatePendingResult>(
      [machine_id = std::move(machine_id), request = std::move(request),
       now_ms](sqlite3* db) mutable {
        if (request.risk_reason.empty()) {
          return common::Result<GatePendingResult>::Failure(
              "invalid_gate", "risk_reason must not be empty");
        }
        if (!request.operation.is_object()) {
          return common::Result<GatePendingResult>::Failure(
              "invalid_gate", "operation must be a JSON object");
        }
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<GatePendingResult>::Failure(ec.message());
        }
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, request.task_id, &task, &found, &ec)) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<GatePendingResult>(
              db, "task_not_found", "task not found");
        }
        if (task.owner_machine != machine_id) {
          return RollbackBusinessFailure<GatePendingResult>(
              db, "task_not_owned", "task is owned by another machine");
        }
        if (task.state != "running") {
          return RollbackBusinessFailure<GatePendingResult>(
              db, "invalid_state", "task is " + task.state);
        }
        const std::string session_id = request.session_id.empty()
                                           ? task.owner_session
                                           : request.session_id;
        const std::string operation_json =
            protocol::SerializeJson(request.operation);
        SqliteStatement insert_stmt = PrepareOn(
            db,
            "INSERT INTO gates (task_id, machine_id, session_id, "
            "operation_json, risk_reason, state, created_at_ms) "
            "VALUES (?, ?, ?, ?, ?, 'pending', ?);",
            &ec);
        if (!insert_stmt) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        insert_stmt.BindInt64(1, task.id);
        insert_stmt.BindText(2, machine_id);
        insert_stmt.BindText(3, session_id);
        insert_stmt.BindText(4, operation_json);
        insert_stmt.BindText(5, request.risk_reason);
        insert_stmt.BindInt64(6, now_ms);
        if (!CheckStep(insert_stmt.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        const std::int64_t gate_id = sqlite3_last_insert_rowid(db);
        SqliteStatement update_stmt = PrepareOn(
            db,
            "UPDATE tasks SET state = 'waiting_gate', updated_at_ms = ? "
            "WHERE id = ? AND state = 'running';",
            &ec);
        if (!update_stmt) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        update_stmt.BindInt64(1, now_ms);
        update_stmt.BindInt64(2, task.id);
        if (!CheckStep(update_stmt.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        if (sqlite3_changes(db) != 1) {
          return RollbackBusinessFailure<GatePendingResult>(
              db, "invalid_state", "task state changed");
        }
        GatePendingResult result;
        if (!LoadGateById(db, gate_id, &result.gate, &found, &ec)) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<GatePendingResult>(
              db, "inserted gate not found");
        }
        if (!LoadTaskById(db, task.id, &result.task, &found, &ec)) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<GatePendingResult>(db,
                                                      "updated task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        return common::Result<GatePendingResult>::Success(std::move(result));
      },
      std::move(complete));
}

void Store::DecideGateAsync(std::int64_t gate_id, bool approve,
                            ResultCompletion<GateDecisionResult> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<GateDecisionResult>(
      [this, gate_id, approve, now_ms](sqlite3* db) {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<GateDecisionResult>::Failure(ec.message());
        }
        GateRecord gate;
        bool found = false;
        if (!LoadGateById(db, gate_id, &gate, &found, &ec)) {
          return RollbackDbFailure<GateDecisionResult>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<GateDecisionResult>(
              db, "gate_not_found", "gate not found");
        }
        if (gate.state != "pending") {
          return RollbackBusinessFailure<GateDecisionResult>(
              db, "invalid_state", "gate is already " + gate.state);
        }
        if (now_ms >= gate.created_at_ms &&
            now_ms - gate.created_at_ms >= gate_ttl_ms_) {
          return RollbackBusinessFailure<GateDecisionResult>(
              db, "gate_expired", "gate has expired");
        }
        TaskRecord task;
        if (!LoadTaskById(db, gate.task_id, &task, &found, &ec)) {
          return RollbackDbFailure<GateDecisionResult>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<GateDecisionResult>(
              db, "task_not_found", "task not found");
        }
        if (task.state != "waiting_gate") {
          return RollbackBusinessFailure<GateDecisionResult>(
              db, "invalid_state", "task is not waiting for a gate");
        }
        const char* gate_state = approve ? "approved" : "denied";
        SqliteStatement gate_stmt = PrepareOn(
            db,
            "UPDATE gates SET state = ?, decided_by = 'operator', "
            "decided_at_ms = ? WHERE id = ? AND state = 'pending';",
            &ec);
        if (!gate_stmt) {
          return RollbackDbFailure<GateDecisionResult>(db, ec.message());
        }
        gate_stmt.BindText(1, gate_state);
        gate_stmt.BindInt64(2, now_ms);
        gate_stmt.BindInt64(3, gate_id);
        if (!CheckStep(gate_stmt.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<GateDecisionResult>(db, ec.message());
        }
        if (sqlite3_changes(db) != 1) {
          return RollbackBusinessFailure<GateDecisionResult>(
              db, "invalid_state", "gate state changed");
        }
        GateDecisionResult result;
        int changes = 0;
        if (!TransitionTaskState(db, task.id, "waiting_gate",
                                 approve ? "running" : "failed", now_ms,
                                 &changes, &ec)) {
          return RollbackDbFailure<GateDecisionResult>(db, ec.message());
        }
        if (changes != 1) {
          return RollbackBusinessFailure<GateDecisionResult>(
              db, "invalid_state", "task state changed");
        }
        if (!approve &&
            !ReleaseActiveLeasesForTask(db, task.id,
                                        &result.released_leases, &ec)) {
          return RollbackDbFailure<GateDecisionResult>(db, ec.message());
        }
        if (!LoadGateById(db, gate_id, &result.gate, &found, &ec)) {
          return RollbackDbFailure<GateDecisionResult>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<GateDecisionResult>(
              db, "decided gate not found");
        }
        if (!LoadTaskById(db, task.id, &result.task, &found, &ec)) {
          return RollbackDbFailure<GateDecisionResult>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<GateDecisionResult>(
              db, "updated task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<GateDecisionResult>(db, ec.message());
        }
        return common::Result<GateDecisionResult>::Success(std::move(result));
      },
      std::move(complete));
}

void Store::ExpireLedgerAsync(std::int64_t now_ms,
                              ResultCompletion<ExpireResult> complete) {
  SubmitDb<ExpireResult>(
      [this, now_ms](sqlite3* db) {
        ErrorCode ec;
        {
          SqliteStatement due_stmt = PrepareOn(
              db,
              "SELECT EXISTS(SELECT 1 FROM leases WHERE state = 'active' "
              "AND expires_at_ms <= ?) OR EXISTS(SELECT 1 FROM gates "
              "WHERE state = 'pending' AND created_at_ms + ? <= ?);",
              &ec);
          if (!due_stmt) {
            return common::Result<ExpireResult>::Failure(ec.message());
          }
          due_stmt.BindInt64(1, now_ms);
          due_stmt.BindInt64(2, gate_ttl_ms_);
          due_stmt.BindInt64(3, now_ms);
          const int rc = due_stmt.Step();
          if (rc != SQLITE_ROW) {
            ec = SqlError(rc == SQLITE_DONE ? SQLITE_ERROR : rc);
            return common::Result<ExpireResult>::Failure(ec.message());
          }
          if (due_stmt.ColumnInt64(0) == 0) {
            return common::Result<ExpireResult>::Success(ExpireResult{});
          }
        }
        if (!BeginTransaction(db, &ec)) {
          return common::Result<ExpireResult>::Failure(ec.message());
        }
        ExpireResult result;
        {
          SqliteStatement leases_stmt = PrepareOn(
              db,
              LeaseReturningSql(
                  "UPDATE leases SET state = 'expired' "
                  "WHERE state = 'active' AND expires_at_ms <= ?"),
              &ec);
          if (!leases_stmt) {
            return RollbackDbFailure<ExpireResult>(db, ec.message());
          }
          leases_stmt.BindInt64(1, now_ms);
          int rc = SQLITE_OK;
          while ((rc = leases_stmt.Step()) == SQLITE_ROW) {
            result.leases.push_back(ReadLeaseRow(leases_stmt));
          }
          if (rc != SQLITE_DONE) {
            ec = SqlError(rc);
            return RollbackDbFailure<ExpireResult>(db, ec.message());
          }
        }
        std::vector<GateRecord> expired_gates;
        {
          SqliteStatement gates_stmt = PrepareOn(
              db,
              "UPDATE gates SET state = 'denied', decided_by = 'expired', "
              "decided_at_ms = ? WHERE state = 'pending' AND "
              "created_at_ms + ? <= ? RETURNING id, task_id, machine_id, "
              "session_id, operation_json, risk_reason, state, "
              "decided_by, decided_at_ms, created_at_ms;",
              &ec);
          if (!gates_stmt) {
            return RollbackDbFailure<ExpireResult>(db, ec.message());
          }
          gates_stmt.BindInt64(1, now_ms);
          gates_stmt.BindInt64(2, gate_ttl_ms_);
          gates_stmt.BindInt64(3, now_ms);
          int rc = SQLITE_OK;
          while ((rc = gates_stmt.Step()) == SQLITE_ROW) {
            expired_gates.push_back(ReadGateRow(gates_stmt));
          }
          if (rc != SQLITE_DONE) {
            ec = SqlError(rc);
            return RollbackDbFailure<ExpireResult>(db, ec.message());
          }
        }
        for (const GateRecord& gate : expired_gates) {
          result.gates.push_back(gate);
          int changes = 0;
          if (!TransitionTaskState(db, gate.task_id, "waiting_gate", "failed",
                                   now_ms, &changes, &ec)) {
            return RollbackDbFailure<ExpireResult>(db, ec.message());
          }
          if (changes > 0 &&
              !ReleaseActiveLeasesForTask(db, gate.task_id, &result.leases,
                                          &ec)) {
            return RollbackDbFailure<ExpireResult>(db, ec.message());
          }
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<ExpireResult>(db, ec.message());
        }
        return common::Result<ExpireResult>::Success(std::move(result));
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
