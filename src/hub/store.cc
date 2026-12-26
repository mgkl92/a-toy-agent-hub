#include "hub/store.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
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

constexpr int kSchemaVersion = 10;
constexpr int kMaxEventSnapshotLimit = 500;
constexpr int kMaxAlertSnapshotLimit = 500;
constexpr int kMaxAgentInboxPage = 100;

constexpr char kSchemaSql[] = R"SQL(
BEGIN IMMEDIATE;
CREATE TABLE IF NOT EXISTS machines (
  machine_id TEXT PRIMARY KEY,
  display_name TEXT NOT NULL DEFAULT '',
  os TEXT NOT NULL DEFAULT '',
  arch TEXT NOT NULL DEFAULT '',
  worker_version TEXT NOT NULL DEFAULT '',
  capabilities_json TEXT NOT NULL DEFAULT '[]',
  repositories_json TEXT NOT NULL DEFAULT '[]',
  runtimes_json TEXT NOT NULL DEFAULT '[]',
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
  state TEXT NOT NULL DEFAULT 'active',
  last_event_ms INTEGER,
  acked_seq INTEGER NOT NULL DEFAULT 0,
  reported_tokens INTEGER NOT NULL DEFAULT 0,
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
  execution_mode TEXT NOT NULL DEFAULT 'launch',
  attach_code_hash TEXT NOT NULL DEFAULT '',
  state TEXT NOT NULL DEFAULT 'pending',
  owner_machine TEXT NOT NULL DEFAULT '',
  owner_session TEXT NOT NULL DEFAULT '',
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL,
  pull_request_json TEXT NOT NULL DEFAULT ''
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
CREATE TABLE IF NOT EXISTS alerts (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  type TEXT NOT NULL,
  dedupe_key TEXT NOT NULL,
  state TEXT NOT NULL DEFAULT 'active',
  machine_id TEXT NOT NULL DEFAULT '',
  session_id TEXT NOT NULL DEFAULT '',
  task_id INTEGER NOT NULL DEFAULT 0,
  branch TEXT NOT NULL DEFAULT '',
  message TEXT NOT NULL DEFAULT '',
  details_json TEXT NOT NULL DEFAULT '{}',
  trigger_count INTEGER NOT NULL DEFAULT 1,
  first_triggered_at_ms INTEGER NOT NULL,
  last_triggered_at_ms INTEGER NOT NULL,
  resolved_at_ms INTEGER,
  notified INTEGER NOT NULL DEFAULT 0
);
CREATE UNIQUE INDEX IF NOT EXISTS alerts_active_key
  ON alerts(type, dedupe_key) WHERE state = 'active';
CREATE INDEX IF NOT EXISTS alerts_state_idx
  ON alerts(state, last_triggered_at_ms);
CREATE TABLE IF NOT EXISTS agent_messages (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  from_machine_id TEXT NOT NULL,
  from_session_id TEXT NOT NULL,
  to_machine_id TEXT NOT NULL,
  to_session_id TEXT NOT NULL,
  body TEXT NOT NULL,
  state TEXT NOT NULL DEFAULT 'queued',
  created_at_ms INTEGER NOT NULL,
  delivered_at_ms INTEGER,
  consumed_at_ms INTEGER
);
CREATE INDEX IF NOT EXISTS agent_messages_target_idx
  ON agent_messages(to_machine_id, state, id);
CREATE TABLE IF NOT EXISTS workspaces (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  machine_id TEXT NOT NULL,
  kind TEXT NOT NULL,
  repo TEXT NOT NULL DEFAULT '',
  base_ref TEXT NOT NULL DEFAULT '',
  branch TEXT NOT NULL DEFAULT '',
  head_commit TEXT NOT NULL DEFAULT '',
  state TEXT NOT NULL DEFAULT 'provisioning',
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS workspaces_machine_idx
  ON workspaces(machine_id, id);
CREATE TABLE IF NOT EXISTS managed_sessions (
  session_id TEXT PRIMARY KEY,
  machine_id TEXT NOT NULL,
  connection_id TEXT NOT NULL DEFAULT '',
  workspace_id INTEGER NOT NULL,
  runtime TEXT NOT NULL,
  runtime_protocol_version INTEGER NOT NULL DEFAULT 0,
  agent_name TEXT NOT NULL DEFAULT '',
  agent_version TEXT NOT NULL DEFAULT '',
  state TEXT NOT NULL DEFAULT 'provisioning',
  active_turn_id TEXT NOT NULL DEFAULT '',
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL,
  closed_at_ms INTEGER,
  error_code TEXT NOT NULL DEFAULT '',
  error_message TEXT NOT NULL DEFAULT '',
  adapter TEXT NOT NULL DEFAULT '',
  capabilities_json TEXT NOT NULL DEFAULT '',
  resume_history_session_id TEXT NOT NULL DEFAULT '',
  FOREIGN KEY (workspace_id) REFERENCES workspaces(id),
  FOREIGN KEY (machine_id) REFERENCES machines(machine_id)
);
CREATE INDEX IF NOT EXISTS managed_sessions_machine_idx
  ON managed_sessions(machine_id, state);
CREATE TABLE IF NOT EXISTS managed_session_turns (
  session_id TEXT NOT NULL,
  turn_id TEXT NOT NULL,
  seq INTEGER NOT NULL,
  state TEXT NOT NULL DEFAULT 'running',
  stop_reason TEXT NOT NULL DEFAULT '',
  error_code TEXT NOT NULL DEFAULT '',
  error_message TEXT NOT NULL DEFAULT '',
  started_at_ms INTEGER NOT NULL,
  completed_at_ms INTEGER,
  PRIMARY KEY (session_id, turn_id),
  UNIQUE (session_id, seq),
  FOREIGN KEY (session_id) REFERENCES managed_sessions(session_id)
    ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS session_items (
  session_id TEXT NOT NULL,
  item_id TEXT NOT NULL,
  item_seq INTEGER NOT NULL,
  turn_id TEXT NOT NULL DEFAULT '',
  kind TEXT NOT NULL,
  payload_json TEXT NOT NULL,
  completed INTEGER NOT NULL DEFAULT 0,
  truncated INTEGER NOT NULL DEFAULT 0,
  outbox_seq INTEGER NOT NULL DEFAULT 0,
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL,
  PRIMARY KEY (session_id, item_id),
  UNIQUE (session_id, item_seq),
  FOREIGN KEY (session_id) REFERENCES managed_sessions(session_id)
    ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS session_items_session_seq_idx
  ON session_items(session_id, item_seq);
PRAGMA user_version = 10;
COMMIT;
)SQL";

constexpr char kMigrationV7ToV8Sql[] = R"SQL(
BEGIN IMMEDIATE;
ALTER TABLE machines ADD COLUMN repositories_json TEXT NOT NULL DEFAULT '[]';
ALTER TABLE machines ADD COLUMN runtimes_json TEXT NOT NULL DEFAULT '[]';
CREATE TABLE workspaces (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  machine_id TEXT NOT NULL,
  kind TEXT NOT NULL,
  repo TEXT NOT NULL DEFAULT '',
  base_ref TEXT NOT NULL DEFAULT '',
  branch TEXT NOT NULL DEFAULT '',
  head_commit TEXT NOT NULL DEFAULT '',
  state TEXT NOT NULL DEFAULT 'provisioning',
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL
);
CREATE INDEX workspaces_machine_idx ON workspaces(machine_id, id);
CREATE TABLE managed_sessions (
  session_id TEXT PRIMARY KEY,
  machine_id TEXT NOT NULL,
  connection_id TEXT NOT NULL DEFAULT '',
  workspace_id INTEGER NOT NULL,
  runtime TEXT NOT NULL,
  runtime_protocol_version INTEGER NOT NULL DEFAULT 0,
  agent_name TEXT NOT NULL DEFAULT '',
  agent_version TEXT NOT NULL DEFAULT '',
  state TEXT NOT NULL DEFAULT 'provisioning',
  active_turn_id TEXT NOT NULL DEFAULT '',
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL,
  closed_at_ms INTEGER,
  error_code TEXT NOT NULL DEFAULT '',
  error_message TEXT NOT NULL DEFAULT '',
  FOREIGN KEY (workspace_id) REFERENCES workspaces(id),
  FOREIGN KEY (machine_id) REFERENCES machines(machine_id)
);
CREATE INDEX managed_sessions_machine_idx
  ON managed_sessions(machine_id, state);
CREATE TABLE managed_session_turns (
  session_id TEXT NOT NULL,
  turn_id TEXT NOT NULL,
  seq INTEGER NOT NULL,
  state TEXT NOT NULL DEFAULT 'running',
  stop_reason TEXT NOT NULL DEFAULT '',
  error_code TEXT NOT NULL DEFAULT '',
  error_message TEXT NOT NULL DEFAULT '',
  started_at_ms INTEGER NOT NULL,
  completed_at_ms INTEGER,
  PRIMARY KEY (session_id, turn_id),
  UNIQUE (session_id, seq),
  FOREIGN KEY (session_id) REFERENCES managed_sessions(session_id)
    ON DELETE CASCADE
);
CREATE TABLE session_items (
  session_id TEXT NOT NULL,
  item_id TEXT NOT NULL,
  item_seq INTEGER NOT NULL,
  turn_id TEXT NOT NULL DEFAULT '',
  kind TEXT NOT NULL,
  payload_json TEXT NOT NULL,
  completed INTEGER NOT NULL DEFAULT 0,
  truncated INTEGER NOT NULL DEFAULT 0,
  outbox_seq INTEGER NOT NULL DEFAULT 0,
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL,
  PRIMARY KEY (session_id, item_id),
  UNIQUE (session_id, item_seq),
  FOREIGN KEY (session_id) REFERENCES managed_sessions(session_id)
    ON DELETE CASCADE
);
CREATE INDEX session_items_session_seq_idx
  ON session_items(session_id, item_seq);
PRAGMA user_version = 8;
COMMIT;
)SQL";

constexpr char kMigrationV8ToV9Sql[] = R"SQL(
BEGIN IMMEDIATE;
ALTER TABLE managed_sessions ADD COLUMN adapter TEXT NOT NULL DEFAULT '';
ALTER TABLE managed_sessions ADD COLUMN capabilities_json TEXT NOT NULL DEFAULT '';
PRAGMA user_version = 9;
COMMIT;
)SQL";

constexpr char kMigrationV9ToV10Sql[] = R"SQL(
BEGIN IMMEDIATE;
ALTER TABLE managed_sessions ADD COLUMN resume_history_session_id TEXT NOT NULL DEFAULT '';
PRAGMA user_version = 10;
COMMIT;
)SQL";

constexpr char kMigrationV6ToV7Sql[] = R"SQL(
BEGIN IMMEDIATE;
ALTER TABLE tasks ADD COLUMN pull_request_json TEXT NOT NULL DEFAULT '';
PRAGMA user_version = 7;
COMMIT;
)SQL";

constexpr char kMigrationV4ToV5Sql[] = R"SQL(
BEGIN IMMEDIATE;
CREATE TABLE agent_messages (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  from_machine_id TEXT NOT NULL,
  from_session_id TEXT NOT NULL,
  to_machine_id TEXT NOT NULL,
  to_session_id TEXT NOT NULL,
  body TEXT NOT NULL,
  state TEXT NOT NULL DEFAULT 'queued',
  created_at_ms INTEGER NOT NULL,
  delivered_at_ms INTEGER
);
CREATE INDEX agent_messages_target_idx
  ON agent_messages(to_machine_id, state, id);
PRAGMA user_version = 5;
COMMIT;
)SQL";

constexpr char kMigrationV5ToV6Sql[] = R"SQL(
BEGIN IMMEDIATE;
ALTER TABLE agent_messages ADD COLUMN consumed_at_ms INTEGER;
PRAGMA user_version = 6;
COMMIT;
)SQL";

constexpr char kMigrationV2ToV3Sql[] = R"SQL(
BEGIN IMMEDIATE;
ALTER TABLE sessions ADD COLUMN reported_tokens INTEGER NOT NULL DEFAULT 0;
UPDATE sessions SET state = CASE
  WHEN machine_id = 'hub-git' THEN 'ended'
  ELSE 'active'
END WHERE state = '';
CREATE TABLE alerts (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  type TEXT NOT NULL,
  dedupe_key TEXT NOT NULL,
  state TEXT NOT NULL DEFAULT 'active',
  machine_id TEXT NOT NULL DEFAULT '',
  session_id TEXT NOT NULL DEFAULT '',
  task_id INTEGER NOT NULL DEFAULT 0,
  branch TEXT NOT NULL DEFAULT '',
  message TEXT NOT NULL DEFAULT '',
  details_json TEXT NOT NULL DEFAULT '{}',
  trigger_count INTEGER NOT NULL DEFAULT 1,
  first_triggered_at_ms INTEGER NOT NULL,
  last_triggered_at_ms INTEGER NOT NULL,
  resolved_at_ms INTEGER,
  notified INTEGER NOT NULL DEFAULT 0
);
CREATE UNIQUE INDEX alerts_active_key
  ON alerts(type, dedupe_key) WHERE state = 'active';
CREATE INDEX alerts_state_idx
  ON alerts(state, last_triggered_at_ms);
PRAGMA user_version = 3;
COMMIT;
)SQL";

constexpr char kMigrationV3ToV4Sql[] = R"SQL(
BEGIN IMMEDIATE;
ALTER TABLE tasks ADD COLUMN execution_mode TEXT NOT NULL DEFAULT 'launch';
ALTER TABLE tasks ADD COLUMN attach_code_hash TEXT NOT NULL DEFAULT '';
PRAGMA user_version = 4;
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

bool EnsureSessionRow(sqlite3* db, std::string_view machine_id,
                      std::string_view session_id, ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "INSERT INTO sessions (machine_id, session_id, state, last_event_ms, "
      "acked_seq) VALUES (?, ?, 'active', NULL, 0) "
      "ON CONFLICT(machine_id, session_id) DO NOTHING;",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindText(1, machine_id);
  stmt.BindText(2, session_id);
  return CheckStep(stmt.Step(), SQLITE_DONE, ec);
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

boost::json::array RepositoriesToJsonArray(
    const std::vector<protocol::RepositoryDescriptor>& repositories) {
  boost::json::array array;
  for (const auto& repository : repositories) {
    boost::json::object item;
    item["name"] = repository.name;
    item["default_base_ref"] = repository.default_base_ref;
    array.push_back(std::move(item));
  }
  return array;
}

boost::json::array RuntimesToJsonArray(
    const std::vector<protocol::RuntimeDescriptor>& runtimes) {
  boost::json::array array;
  for (const auto& runtime : runtimes) {
    boost::json::object item;
    item["name"] = runtime.name;
    item["protocol_version"] = runtime.protocol_version;
    item["available"] = runtime.available;
    item["agent_name"] = runtime.agent_name;
    item["agent_version"] = runtime.agent_version;
    if (!runtime.adapter.empty()) {
      item["adapter"] = runtime.adapter;
    }
    if (runtime.capabilities.has_value()) {
      item["capabilities"] =
          protocol::SessionCapabilitiesToJson(*runtime.capabilities);
    }
    array.push_back(std::move(item));
  }
  return array;
}

std::vector<protocol::RepositoryDescriptor> ParseStoredRepositories(
    const std::string& text) {
  std::vector<protocol::RepositoryDescriptor> repositories;
  const boost::json::value parsed = ParseStoredJson(text);
  if (!parsed.is_array()) {
    return repositories;
  }
  for (const boost::json::value& value : parsed.get_array()) {
    if (!value.is_object()) {
      continue;
    }
    const boost::json::object& object = value.as_object();
    const boost::json::value* name = object.if_contains("name");
    if (name == nullptr || !name->is_string()) {
      continue;
    }
    protocol::RepositoryDescriptor descriptor;
    descriptor.name = std::string(name->as_string());
    const boost::json::value* base_ref =
        object.if_contains("default_base_ref");
    if (base_ref != nullptr && base_ref->is_string()) {
      descriptor.default_base_ref = std::string(base_ref->as_string());
    }
    repositories.push_back(std::move(descriptor));
  }
  return repositories;
}

std::vector<protocol::RuntimeDescriptor> ParseStoredRuntimes(
    const std::string& text) {
  std::vector<protocol::RuntimeDescriptor> runtimes;
  const boost::json::value parsed = ParseStoredJson(text);
  if (!parsed.is_array()) {
    return runtimes;
  }
  for (const boost::json::value& value : parsed.get_array()) {
    if (!value.is_object()) {
      continue;
    }
    const boost::json::object& object = value.as_object();
    const boost::json::value* name = object.if_contains("name");
    if (name == nullptr || !name->is_string()) {
      continue;
    }
    protocol::RuntimeDescriptor descriptor;
    descriptor.name = std::string(name->as_string());
    const boost::json::value* version =
        object.if_contains("protocol_version");
    if (version != nullptr && version->is_int64()) {
      descriptor.protocol_version = static_cast<int>(version->get_int64());
    }
    const boost::json::value* available = object.if_contains("available");
    if (available != nullptr && available->is_bool()) {
      descriptor.available = available->get_bool();
    }
    const boost::json::value* agent_name = object.if_contains("agent_name");
    if (agent_name != nullptr && agent_name->is_string()) {
      descriptor.agent_name = std::string(agent_name->as_string());
    }
    const boost::json::value* agent_version =
        object.if_contains("agent_version");
    if (agent_version != nullptr && agent_version->is_string()) {
      descriptor.agent_version = std::string(agent_version->as_string());
    }
    const boost::json::value* adapter = object.if_contains("adapter");
    if (adapter != nullptr && adapter->is_string()) {
      descriptor.adapter = std::string(adapter->as_string());
    }
    const boost::json::value* capabilities =
        object.if_contains("capabilities");
    if (capabilities != nullptr && capabilities->is_object()) {
      auto parsed = protocol::ParseSessionCapabilities(
          capabilities->get_object());
      if (parsed.ok()) {
        descriptor.capabilities = std::move(parsed).TakeValue();
      }
    }
    runtimes.push_back(std::move(descriptor));
  }
  return runtimes;
}

std::string SessionCapabilitiesToStoredJson(
    const std::optional<protocol::SessionCapabilities>& capabilities) {
  if (!capabilities.has_value()) {
    return std::string();
  }
  return protocol::SerializeJson(
      protocol::SessionCapabilitiesToJson(*capabilities));
}

std::optional<protocol::SessionCapabilities> ParseStoredSessionCapabilities(
    const std::string& text) {
  if (text.empty()) {
    return std::nullopt;
  }
  const boost::json::value parsed = ParseStoredJson(text);
  if (!parsed.is_object()) {
    return std::nullopt;
  }
  auto capabilities =
      protocol::ParseSessionCapabilities(parsed.get_object());
  if (!capabilities.ok()) {
    return std::nullopt;
  }
  return std::move(capabilities).TakeValue();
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

boost::json::object BuildPullRequestJson(const PullRequestRecord& pull_request) {
  boost::json::object object;
  object["number"] = pull_request.number;
  object["url"] = pull_request.url;
  object["state"] = pull_request.state;
  object["title"] = pull_request.title;
  object["head_branch"] = pull_request.head_branch;
  object["base_branch"] = pull_request.base_branch;
  object["created_at_ms"] = pull_request.created_at_ms;
  object["updated_at_ms"] = pull_request.updated_at_ms;
  if (pull_request.merged_at_ms.has_value()) {
    object["merged_at_ms"] = *pull_request.merged_at_ms;
  } else {
    object["merged_at_ms"] = nullptr;
  }
  return object;
}

std::string SerializeStoredPullRequest(const PullRequestRecord& pull_request) {
  return protocol::SerializeJson(
      boost::json::value(BuildPullRequestJson(pull_request)));
}

std::optional<PullRequestRecord> ParseStoredPullRequest(
    std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  auto parsed = protocol::ParseJson(text);
  if (!parsed.ok() || !parsed.value().is_object()) {
    return std::nullopt;
  }
  const boost::json::object& object = parsed.value().as_object();
  const boost::json::value* number = object.if_contains("number");
  const boost::json::value* url = object.if_contains("url");
  const boost::json::value* state = object.if_contains("state");
  if (number == nullptr || !number->is_int64() ||
      number->get_int64() < 1 || url == nullptr || !url->is_string() ||
      state == nullptr || !state->is_string()) {
    return std::nullopt;
  }
  PullRequestRecord pull_request;
  pull_request.number = number->get_int64();
  pull_request.url = std::string(url->as_string());
  pull_request.state = std::string(state->as_string());
  auto read_string = [&object](const char* key) -> std::string {
    const boost::json::value* value = object.if_contains(key);
    if (value == nullptr || !value->is_string()) {
      return {};
    }
    return std::string(value->as_string());
  };
  pull_request.title = read_string("title");
  pull_request.head_branch = read_string("head_branch");
  pull_request.base_branch = read_string("base_branch");
  const boost::json::value* created = object.if_contains("created_at_ms");
  if (created != nullptr && created->is_int64()) {
    pull_request.created_at_ms = created->get_int64();
  }
  const boost::json::value* updated = object.if_contains("updated_at_ms");
  if (updated != nullptr && updated->is_int64()) {
    pull_request.updated_at_ms = updated->get_int64();
  }
  const boost::json::value* merged = object.if_contains("merged_at_ms");
  if (merged != nullptr && !merged->is_null()) {
    if (!merged->is_int64()) {
      return std::nullopt;
    }
    pull_request.merged_at_ms = merged->get_int64();
  }
  return pull_request;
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
  task.execution_mode = stmt.ColumnText(13);
  task.pull_request =
      ParseStoredPullRequest(stmt.ColumnText(14));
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

std::vector<std::string> MissingCapabilities(
    const std::vector<std::string>& required,
    const std::vector<std::string>& available) {
  std::vector<std::string> missing;
  for (const std::string& capability : required) {
    if (std::find(available.begin(), available.end(), capability) ==
        available.end()) {
      missing.push_back(capability);
    }
  }
  return missing;
}

common::Result<std::optional<LeaseRecord>> FindMachineLeaseConflict(
    sqlite3* db, const std::string& machine_id, const std::string& repo,
    const std::vector<std::string>& path_scope, std::int64_t now_ms) {
  ErrorCode ec;
  SqliteStatement leases_stmt = PrepareOn(
      db,
      LeaseSelectSql(
          "FROM leases WHERE holder_machine = ? AND repo = ? "
          "AND state = 'active' AND expires_at_ms > ?;"),
      &ec);
  if (!leases_stmt) {
    return common::Result<std::optional<LeaseRecord>>::Failure(ec.message());
  }
  leases_stmt.BindText(1, machine_id);
  leases_stmt.BindText(2, repo);
  leases_stmt.BindInt64(3, now_ms);
  int rc = SQLITE_OK;
  while ((rc = leases_stmt.Step()) == SQLITE_ROW) {
    const LeaseRecord lease = ReadLeaseRow(leases_stmt);
    for (const std::string& scope : path_scope) {
      if (common::PathGlobsOverlap(scope, lease.path_glob)) {
        return common::Result<std::optional<LeaseRecord>>::Success(lease);
      }
    }
  }
  if (rc != SQLITE_DONE) {
    return common::Result<std::optional<LeaseRecord>>::Failure(
        SqlError(rc).message());
  }
  return common::Result<std::optional<LeaseRecord>>::Success(std::nullopt);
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

constexpr char kAgentMessageColumns[] =
    "id, from_machine_id, from_session_id, to_machine_id, to_session_id, "
    "body, state, created_at_ms, delivered_at_ms, consumed_at_ms";

std::string AgentMessageSelectSql(std::string_view tail) {
  return "SELECT " + std::string(kAgentMessageColumns) + " " +
         std::string(tail);
}

protocol::AgentMessage ReadAgentMessageRow(SqliteStatement& stmt) {
  protocol::AgentMessage message;
  message.id = stmt.ColumnInt64(0);
  message.from_machine_id = stmt.ColumnText(1);
  message.from_session_id = stmt.ColumnText(2);
  message.to_machine_id = stmt.ColumnText(3);
  message.to_session_id = stmt.ColumnText(4);
  message.body = stmt.ColumnText(5);
  message.state = stmt.ColumnText(6);
  message.created_at_ms = stmt.ColumnInt64(7);
  if (!stmt.IsNull(8)) {
    message.delivered_at_ms = stmt.ColumnInt64(8);
  }
  if (!stmt.IsNull(9)) {
    message.consumed_at_ms = stmt.ColumnInt64(9);
  }
  return message;
}

common::Result<protocol::AgentMessage> InsertAgentMessage(
    sqlite3* db, std::string_view from_machine_id,
    std::string_view from_session_id, std::string_view target_machine_id,
    std::string_view target_session_id, std::string_view body,
    bool ensure_sender_session, std::int64_t now_ms) {
  ErrorCode ec;
  if (!BeginTransaction(db, &ec)) {
    return common::Result<protocol::AgentMessage>::Failure(ec.message());
  }
  {
    SqliteStatement target_stmt = PrepareOn(
        db, "SELECT 1 FROM machines WHERE machine_id = ?;", &ec);
    if (!target_stmt) {
      return RollbackDbFailure<protocol::AgentMessage>(db, ec.message());
    }
    target_stmt.BindText(1, target_machine_id);
    const int rc = target_stmt.Step();
    if (rc == SQLITE_DONE) {
      return RollbackBusinessFailure<protocol::AgentMessage>(
          db, "machine_not_found", "target machine not found");
    }
    if (rc != SQLITE_ROW) {
      return RollbackDbFailure<protocol::AgentMessage>(
          db, SqlError(rc).message());
    }
  }
  if (ensure_sender_session &&
      !EnsureSessionRow(db, from_machine_id, from_session_id, &ec)) {
    return RollbackDbFailure<protocol::AgentMessage>(db, ec.message());
  }
  if (!EnsureSessionRow(db, target_machine_id, target_session_id, &ec)) {
    return RollbackDbFailure<protocol::AgentMessage>(db, ec.message());
  }
  SqliteStatement insert_stmt = PrepareOn(
      db,
      "INSERT INTO agent_messages (from_machine_id, from_session_id, "
      "to_machine_id, to_session_id, body, state, created_at_ms, "
      "delivered_at_ms) VALUES (?, ?, ?, ?, ?, 'queued', ?, NULL);",
      &ec);
  if (!insert_stmt) {
    return RollbackDbFailure<protocol::AgentMessage>(db, ec.message());
  }
  insert_stmt.BindText(1, from_machine_id);
  insert_stmt.BindText(2, from_session_id);
  insert_stmt.BindText(3, target_machine_id);
  insert_stmt.BindText(4, target_session_id);
  insert_stmt.BindText(5, body);
  insert_stmt.BindInt64(6, now_ms);
  if (!CheckStep(insert_stmt.Step(), SQLITE_DONE, &ec)) {
    return RollbackDbFailure<protocol::AgentMessage>(db, ec.message());
  }
  const std::int64_t message_id = sqlite3_last_insert_rowid(db);
  SqliteStatement select_stmt = PrepareOn(
      db, AgentMessageSelectSql("FROM agent_messages WHERE id = ?;"), &ec);
  if (!select_stmt) {
    return RollbackDbFailure<protocol::AgentMessage>(db, ec.message());
  }
  select_stmt.BindInt64(1, message_id);
  const int select_rc = select_stmt.Step();
  if (select_rc != SQLITE_ROW) {
    return RollbackDbFailure<protocol::AgentMessage>(
        db, SqlError(select_rc == SQLITE_DONE ? SQLITE_ERROR : select_rc)
                .message());
  }
  protocol::AgentMessage created = ReadAgentMessageRow(select_stmt);
  if (!CommitTransaction(db, &ec)) {
    return RollbackDbFailure<protocol::AgentMessage>(db, ec.message());
  }
  return common::Result<protocol::AgentMessage>::Success(std::move(created));
}

constexpr char kAlertColumns[] =
    "id, type, dedupe_key, state, machine_id, session_id, task_id, branch, "
    "message, details_json, trigger_count, first_triggered_at_ms, "
    "last_triggered_at_ms, resolved_at_ms";

std::string AlertSelectSql(std::string_view tail) {
  return "SELECT " + std::string(kAlertColumns) + " " + std::string(tail);
}

AlertRecord ReadAlertRow(SqliteStatement& stmt) {
  AlertRecord alert;
  alert.id = stmt.ColumnInt64(0);
  alert.type = stmt.ColumnText(1);
  alert.dedupe_key = stmt.ColumnText(2);
  alert.state = stmt.ColumnText(3);
  alert.machine_id = stmt.ColumnText(4);
  alert.session_id = stmt.ColumnText(5);
  alert.task_id = stmt.ColumnInt64(6);
  alert.branch = stmt.ColumnText(7);
  alert.message = stmt.ColumnText(8);
  alert.details = ParseStoredJson(stmt.ColumnText(9));
  alert.trigger_count = stmt.ColumnInt64(10);
  alert.first_triggered_at_ms = stmt.ColumnInt64(11);
  alert.last_triggered_at_ms = stmt.ColumnInt64(12);
  if (!stmt.IsNull(13)) {
    alert.resolved_at_ms = stmt.ColumnInt64(13);
  }
  return alert;
}

struct AlertTrigger {
  std::string type;
  std::string dedupe_key;
  std::string machine_id;
  std::string session_id;
  std::int64_t task_id = 0;
  std::string branch;
  std::string message;
  boost::json::object details;
  bool increment_existing = true;
};

bool TriggerAlert(sqlite3* db, const AlertTrigger& trigger,
                  std::int64_t now_ms, ErrorCode* ec) {
  const std::string details_json =
      protocol::SerializeJson(boost::json::value(trigger.details));
  std::int64_t existing_id = 0;
  {
    SqliteStatement find = PrepareOn(
        db,
        "SELECT id FROM alerts WHERE type = ? AND dedupe_key = ? AND "
        "state = 'active';",
        ec);
    if (!find) {
      return false;
    }
    find.BindText(1, trigger.type);
    find.BindText(2, trigger.dedupe_key);
    const int rc = find.Step();
    if (rc == SQLITE_ROW) {
      existing_id = find.ColumnInt64(0);
    } else if (rc != SQLITE_DONE) {
      *ec = SqlError(rc);
      return false;
    }
  }
  if (existing_id > 0) {
    if (!trigger.increment_existing) {
      return true;
    }
    SqliteStatement update = PrepareOn(
        db,
        "UPDATE alerts SET machine_id = ?, session_id = ?, task_id = ?, "
        "branch = ?, message = ?, details_json = ?, "
        "trigger_count = trigger_count + 1, last_triggered_at_ms = ?, "
        "notified = 0 WHERE id = ?;",
        ec);
    if (!update) {
      return false;
    }
    update.BindText(1, trigger.machine_id);
    update.BindText(2, trigger.session_id);
    update.BindInt64(3, trigger.task_id);
    update.BindText(4, trigger.branch);
    update.BindText(5, trigger.message);
    update.BindText(6, details_json);
    update.BindInt64(7, now_ms);
    update.BindInt64(8, existing_id);
    return CheckStep(update.Step(), SQLITE_DONE, ec);
  }
  SqliteStatement insert = PrepareOn(
      db,
      "INSERT INTO alerts (type, dedupe_key, state, machine_id, "
      "session_id, task_id, branch, message, details_json, trigger_count, "
      "first_triggered_at_ms, last_triggered_at_ms, resolved_at_ms, "
      "notified) VALUES (?, ?, 'active', ?, ?, ?, ?, ?, ?, 1, ?, ?, "
      "NULL, 0);",
      ec);
  if (!insert) {
    return false;
  }
  insert.BindText(1, trigger.type);
  insert.BindText(2, trigger.dedupe_key);
  insert.BindText(3, trigger.machine_id);
  insert.BindText(4, trigger.session_id);
  insert.BindInt64(5, trigger.task_id);
  insert.BindText(6, trigger.branch);
  insert.BindText(7, trigger.message);
  insert.BindText(8, details_json);
  insert.BindInt64(9, now_ms);
  insert.BindInt64(10, now_ms);
  return CheckStep(insert.Step(), SQLITE_DONE, ec);
}

bool ResolveAlertByKey(sqlite3* db, std::string_view type,
                       std::string_view dedupe_key, std::int64_t now_ms,
                       ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "UPDATE alerts SET state = 'resolved', resolved_at_ms = ?, "
      "notified = 0 WHERE type = ? AND dedupe_key = ? AND "
      "state = 'active';",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindInt64(1, now_ms);
  stmt.BindText(2, type);
  stmt.BindText(3, dedupe_key);
  return CheckStep(stmt.Step(), SQLITE_DONE, ec);
}

bool ResolveAlertById(sqlite3* db, std::int64_t alert_id,
                      std::int64_t now_ms, ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "UPDATE alerts SET state = 'resolved', resolved_at_ms = ?, "
      "notified = 0 WHERE id = ? AND state = 'active';",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindInt64(1, now_ms);
  stmt.BindInt64(2, alert_id);
  return CheckStep(stmt.Step(), SQLITE_DONE, ec);
}

std::string SessionAlertKey(std::string_view machine_id,
                            std::string_view session_id) {
  std::string key(machine_id);
  key.push_back('|');
  key.append(session_id);
  return key;
}

bool JsonNonNegativeInt64(const boost::json::value& value,
                          std::int64_t* out) {
  if (value.is_int64()) {
    if (value.get_int64() < 0) {
      return false;
    }
    *out = value.get_int64();
    return true;
  }
  if (value.is_uint64()) {
    const std::uint64_t parsed = value.get_uint64();
    if (parsed > static_cast<std::uint64_t>(
                     std::numeric_limits<std::int64_t>::max())) {
      return false;
    }
    *out = static_cast<std::int64_t>(parsed);
    return true;
  }
  if (value.is_double()) {
    const double parsed = value.get_double();
    if (!(parsed >= 0.0) || parsed > 9.0e15) {
      return false;
    }
    *out = static_cast<std::int64_t>(parsed);
    return true;
  }
  return false;
}

bool ReadJsonInt64(const boost::json::object& object, std::string_view key,
                   std::int64_t* out) {
  const boost::json::value* value = object.if_contains(key);
  return value != nullptr && JsonNonNegativeInt64(*value, out);
}

std::string ReadJsonStringOrEmpty(const boost::json::object& object,
                                  std::string_view key) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_string()) {
    return {};
  }
  return std::string(value->as_string());
}

bool UsageTokensFromPayload(const boost::json::value& payload,
                            std::int64_t* out) {
  if (!payload.is_object()) {
    return false;
  }
  const boost::json::object& object = payload.as_object();
  const boost::json::value* total = object.if_contains("total_tokens");
  if (total != nullptr && JsonNonNegativeInt64(*total, out)) {
    return true;
  }
  constexpr const char* kTokenFields[] = {
      "input_tokens", "output_tokens", "cache_read_tokens",
      "cache_write_tokens", "reasoning_tokens"};
  const std::int64_t max_value = std::numeric_limits<std::int64_t>::max();
  std::int64_t sum = 0;
  bool found = false;
  for (const char* key : kTokenFields) {
    const boost::json::value* value = object.if_contains(key);
    std::int64_t parsed = 0;
    if (value == nullptr || !JsonNonNegativeInt64(*value, &parsed)) {
      continue;
    }
    found = true;
    if (parsed > max_value - sum) {
      sum = max_value;
    } else {
      sum += parsed;
    }
  }
  if (found) {
    *out = sum;
  }
  return found;
}

bool LoadTaskById(sqlite3* db, std::int64_t task_id, TaskRecord* task,
                  bool* found, ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "SELECT id, title, goal, repo, base_ref, branch, "
      "required_capabilities_json, path_scope_json, state, owner_machine, "
      "owner_session, created_at_ms, updated_at_ms, execution_mode, "
      "pull_request_json FROM tasks WHERE id = ?;",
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

bool LoadLatestTaskForSession(sqlite3* db, std::string_view machine_id,
                              std::string_view session_id, TaskRecord* task,
                              bool* found, ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "SELECT id, title, goal, repo, base_ref, branch, "
      "required_capabilities_json, path_scope_json, state, owner_machine, "
      "owner_session, created_at_ms, updated_at_ms, execution_mode, "
      "pull_request_json FROM tasks "
      "WHERE owner_machine = ? AND owner_session = ? "
      "ORDER BY id DESC LIMIT 1;",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindText(1, machine_id);
  stmt.BindText(2, session_id);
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

bool LoadManagedSessionById(sqlite3* db, std::string_view session_id,
                            ManagedSessionRecord* session, bool* found,
                            ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "SELECT ms.session_id, ms.machine_id, ms.connection_id, "
      "ms.workspace_id, ms.runtime, ms.runtime_protocol_version, "
      "ms.agent_name, ms.agent_version, ms.state, ms.active_turn_id, "
      "ms.created_at_ms, ms.updated_at_ms, ms.closed_at_ms, ms.error_code, "
      "ms.error_message, w.machine_id, w.kind, w.repo, w.base_ref, "
      "w.branch, w.head_commit, w.state, w.created_at_ms, "
      "w.updated_at_ms, (SELECT COALESCE(MAX(si.item_seq), 0) FROM "
      "session_items si WHERE si.session_id = ms.session_id), "
      "ms.adapter, ms.capabilities_json, ms.resume_history_session_id "
      "FROM managed_sessions ms JOIN workspaces w "
      "ON w.id = ms.workspace_id WHERE ms.session_id = ?;",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindText(1, session_id);
  const int rc = stmt.Step();
  if (rc == SQLITE_DONE) {
    *found = false;
    return true;
  }
  if (rc != SQLITE_ROW) {
    *ec = SqlError(rc);
    return false;
  }
  *found = true;
  ManagedSessionRecord record;
  record.session_id = stmt.ColumnText(0);
  record.machine_id = stmt.ColumnText(1);
  record.connection_id = stmt.ColumnText(2);
  record.workspace_id = stmt.ColumnInt64(3);
  record.runtime = stmt.ColumnText(4);
  record.runtime_protocol_version = static_cast<int>(stmt.ColumnInt64(5));
  record.agent_name = stmt.ColumnText(6);
  record.agent_version = stmt.ColumnText(7);
  record.state = stmt.ColumnText(8);
  record.active_turn_id = stmt.ColumnText(9);
  record.created_at_ms = stmt.ColumnInt64(10);
  record.updated_at_ms = stmt.ColumnInt64(11);
  if (!stmt.IsNull(12)) {
    record.closed_at_ms = stmt.ColumnInt64(12);
  }
  record.error_code = stmt.ColumnText(13);
  record.error_message = stmt.ColumnText(14);
  WorkspaceRecord workspace;
  workspace.id = record.workspace_id;
  workspace.machine_id = stmt.ColumnText(15);
  workspace.kind = stmt.ColumnText(16);
  workspace.repo = stmt.ColumnText(17);
  workspace.base_ref = stmt.ColumnText(18);
  workspace.branch = stmt.ColumnText(19);
  workspace.head_commit = stmt.ColumnText(20);
  workspace.state = stmt.ColumnText(21);
  workspace.created_at_ms = stmt.ColumnInt64(22);
  workspace.updated_at_ms = stmt.ColumnInt64(23);
  record.last_item_seq = stmt.ColumnInt64(24);
  record.adapter = stmt.ColumnText(25);
  record.capabilities =
      ParseStoredSessionCapabilities(stmt.ColumnText(26));
  record.resume_history_session_id = stmt.ColumnText(27);
  record.workspace = std::move(workspace);
  *session = std::move(record);
  return true;
}

bool LoadWorkspaceById(sqlite3* db, std::int64_t workspace_id,
                       WorkspaceRecord* workspace, bool* found,
                       ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "SELECT id, machine_id, kind, repo, base_ref, branch, head_commit, "
      "state, created_at_ms, updated_at_ms FROM workspaces WHERE id = ?;",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindInt64(1, workspace_id);
  const int rc = stmt.Step();
  if (rc == SQLITE_DONE) {
    *found = false;
    return true;
  }
  if (rc != SQLITE_ROW) {
    *ec = SqlError(rc);
    return false;
  }
  *found = true;
  workspace->id = stmt.ColumnInt64(0);
  workspace->machine_id = stmt.ColumnText(1);
  workspace->kind = stmt.ColumnText(2);
  workspace->repo = stmt.ColumnText(3);
  workspace->base_ref = stmt.ColumnText(4);
  workspace->branch = stmt.ColumnText(5);
  workspace->head_commit = stmt.ColumnText(6);
  workspace->state = stmt.ColumnText(7);
  workspace->created_at_ms = stmt.ColumnInt64(8);
  workspace->updated_at_ms = stmt.ColumnInt64(9);
  return true;
}

bool HasActiveSessionForWorkspace(sqlite3* db, std::int64_t workspace_id,
                                  bool* active, ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "SELECT 1 FROM managed_sessions WHERE workspace_id = ? AND "
      "state IN ('provisioning', 'idle', 'running', 'waiting_gate') "
      "LIMIT 1;",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindInt64(1, workspace_id);
  const int rc = stmt.Step();
  if (rc == SQLITE_ROW) {
    *active = true;
    return true;
  }
  if (rc == SQLITE_DONE) {
    *active = false;
    return true;
  }
  *ec = SqlError(rc);
  return false;
}

bool LoadManagedSessionTurns(sqlite3* db, std::string_view session_id,
                             std::vector<ManagedSessionTurnRecord>* turns,
                             ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "SELECT session_id, turn_id, seq, state, stop_reason, error_code, "
      "error_message, started_at_ms, completed_at_ms "
      "FROM managed_session_turns WHERE session_id = ? ORDER BY seq;",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindText(1, session_id);
  int rc = SQLITE_OK;
  while ((rc = stmt.Step()) == SQLITE_ROW) {
    ManagedSessionTurnRecord turn;
    turn.session_id = stmt.ColumnText(0);
    turn.turn_id = stmt.ColumnText(1);
    turn.seq = stmt.ColumnInt64(2);
    turn.state = stmt.ColumnText(3);
    turn.stop_reason = stmt.ColumnText(4);
    turn.error_code = stmt.ColumnText(5);
    turn.error_message = stmt.ColumnText(6);
    turn.started_at_ms = stmt.ColumnInt64(7);
    if (!stmt.IsNull(8)) {
      turn.completed_at_ms = stmt.ColumnInt64(8);
    }
    turns->push_back(std::move(turn));
  }
  if (rc != SQLITE_DONE) {
    *ec = SqlError(rc);
    return false;
  }
  return true;
}

bool ExpirePendingSessionGatesOnDb(sqlite3* db, std::string_view session_id,
                                   std::int64_t now_ms, ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "UPDATE gates SET state = 'denied', decided_by = 'expired', "
      "decided_at_ms = ? WHERE task_id = 0 AND session_id = ? "
      "AND state = 'pending';",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindInt64(1, now_ms);
  stmt.BindText(2, session_id);
  return CheckStep(stmt.Step(), SQLITE_DONE, ec);
}

bool UpdateManagedTaskStateForSessionOnDb(sqlite3* db,
                                          std::string_view session_id,
                                          std::string_view from_state,
                                          std::string_view to_state,
                                          std::int64_t now_ms,
                                          ErrorCode* ec) {
  std::string sql =
      "UPDATE tasks SET state = ?, updated_at_ms = ? "
      "WHERE owner_session = ? AND execution_mode = 'managed' "
      "AND state NOT IN ('done', 'failed', 'cancelled')";
  if (!from_state.empty()) {
    sql += " AND state = ?";
  }
  sql += ";";
  SqliteStatement stmt = PrepareOn(db, sql, ec);
  if (!stmt) {
    return false;
  }
  stmt.BindText(1, to_state);
  stmt.BindInt64(2, now_ms);
  stmt.BindText(3, session_id);
  if (!from_state.empty()) {
    stmt.BindText(4, from_state);
  }
  return CheckStep(stmt.Step(), SQLITE_DONE, ec);
}

bool RefreshSessionRunningAfterGateOnDb(sqlite3* db,
                                        std::string_view session_id,
                                        std::int64_t now_ms,
                                        ErrorCode* ec) {
  SqliteStatement stmt = PrepareOn(
      db,
      "UPDATE managed_sessions SET state = 'running', updated_at_ms = ? "
      "WHERE session_id = ? AND state = 'waiting_gate' AND NOT EXISTS ("
      "SELECT 1 FROM gates WHERE task_id = 0 AND session_id = ? "
      "AND state = 'pending');",
      ec);
  if (!stmt) {
    return false;
  }
  stmt.BindInt64(1, now_ms);
  stmt.BindText(2, session_id);
  stmt.BindText(3, session_id);
  if (!CheckStep(stmt.Step(), SQLITE_DONE, ec)) {
    return false;
  }
  if (sqlite3_changes(db) > 0) {
    if (!UpdateManagedTaskStateForSessionOnDb(
            db, session_id, "waiting_gate", "running", now_ms, ec)) {
      return false;
    }
  }
  return true;
}

bool CompleteActiveTurnRuntimeLostOnDb(sqlite3* db,
                                       ManagedSessionRecord& session,
                                       std::string_view code,
                                       std::string_view message,
                                       std::int64_t now_ms, ErrorCode* ec) {
  if (!session.active_turn_id.empty()) {
    SqliteStatement turn_stmt = PrepareOn(
        db,
        "UPDATE managed_session_turns SET state = 'completed', "
        "stop_reason = 'runtime_lost', error_code = ?, error_message = ?, "
        "completed_at_ms = ? WHERE session_id = ? AND turn_id = ? "
        "AND state = 'running';",
        ec);
    if (!turn_stmt) {
      return false;
    }
    turn_stmt.BindText(1, code);
    turn_stmt.BindText(2, message);
    turn_stmt.BindInt64(3, now_ms);
    turn_stmt.BindText(4, session.session_id);
    turn_stmt.BindText(5, session.active_turn_id);
    if (!CheckStep(turn_stmt.Step(), SQLITE_DONE, ec)) {
      return false;
    }
  }
  SqliteStatement session_stmt = PrepareOn(
      db,
      "UPDATE managed_sessions SET state = 'lost', active_turn_id = '', "
      "updated_at_ms = ?, error_code = ?, error_message = ? "
      "WHERE session_id = ?;",
      ec);
  if (!session_stmt) {
    return false;
  }
  session_stmt.BindInt64(1, now_ms);
  session_stmt.BindText(2, code);
  session_stmt.BindText(3, message);
  session_stmt.BindText(4, session.session_id);
  if (!CheckStep(session_stmt.Step(), SQLITE_DONE, ec)) {
    return false;
  }
  if (!ExpirePendingSessionGatesOnDb(db, session.session_id, now_ms, ec)) {
    return false;
  }
  session.state = "lost";
  session.active_turn_id.clear();
  session.updated_at_ms = now_ms;
  session.error_code = std::string(code);
  session.error_message = std::string(message);
  return true;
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

protocol::TaskCapabilities ComputeTaskCapabilities(const TaskRecord& task) {
  protocol::TaskCapabilities capabilities;
  capabilities.can_cancel = !IsTerminalTaskState(task.state);
  const std::string mode = task.execution_mode.empty()
                               ? std::string(protocol::kExecutionModeLaunch)
                               : task.execution_mode;
  const bool managed = mode == protocol::kExecutionModeManaged;
  const bool attach = mode == protocol::kExecutionModeAttach;
  capabilities.attach_code = attach && task.state == "pending";
  capabilities.can_create_pr =
      !task.branch.empty() && !task.pull_request.has_value();
  capabilities.can_refresh_pr = task.pull_request.has_value();
  capabilities.can_export_checkpoint =
      !task.owner_machine.empty() && !task.owner_session.empty();
  capabilities.can_open_session =
      managed && !task.owner_session.empty();
  capabilities.can_prompt = managed;
  capabilities.workspace_files = managed;
  capabilities.workspace_git = managed;
  capabilities.workspace_remove = managed;
  capabilities.inbox_messages = attach;
  return capabilities;
}

}  // namespace

boost::json::object PullRequestToJson(const PullRequestRecord& pull_request) {
  return BuildPullRequestJson(pull_request);
}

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
  object["execution_mode"] = task.execution_mode;
  object["state"] = task.state;
  object["owner_machine"] = task.owner_machine;
  object["owner_session"] = task.owner_session;
  object["created_at_ms"] = task.created_at_ms;
  object["updated_at_ms"] = task.updated_at_ms;
  if (task.pull_request.has_value()) {
    object["pull_request"] = PullRequestToJson(*task.pull_request);
  } else {
    object["pull_request"] = nullptr;
  }
  object["capabilities"] =
      protocol::TaskCapabilitiesToJson(ComputeTaskCapabilities(task));
  return object;
}

boost::json::object TaskDetailToJson(const TaskDetailRecord& detail) {
  boost::json::object task_json = TaskToJson(detail.task);
  protocol::TaskCapabilities capabilities =
      ComputeTaskCapabilities(detail.task);
  if (detail.has_session) {
    const protocol::SessionCapabilities session_capabilities =
        protocol::EffectiveSessionCapabilities(
            detail.session.session.adapter,
            detail.session.session.capabilities);
    capabilities.can_prompt =
        capabilities.can_prompt && session_capabilities.can_prompt;
    capabilities.workspace_files =
        capabilities.workspace_files && session_capabilities.workspace_files;
    capabilities.workspace_git =
        capabilities.workspace_git && session_capabilities.workspace_git;
    capabilities.workspace_remove =
        capabilities.workspace_remove && session_capabilities.workspace_remove;
    capabilities.inbox_messages =
        capabilities.inbox_messages && session_capabilities.inbox_messages;
  }
  boost::json::object capabilities_json =
      protocol::TaskCapabilitiesToJson(capabilities);
  task_json["capabilities"] = capabilities_json;
  boost::json::object object = task_json;
  object["ok"] = true;
  object["task"] = std::move(task_json);
  object["capabilities"] = std::move(capabilities_json);
  if (detail.has_session) {
    object["session"] = ManagedSessionDetailToJson(detail.session);
    object["workspace"] =
        WorkspaceToJson(detail.session.session.workspace);
    object["session_id"] = detail.session.session.session_id;
  } else {
    object["session"] = nullptr;
    object["workspace"] = nullptr;
  }
  boost::json::array gates;
  for (const GateRecord& gate : detail.gates) {
    gates.push_back(GateToJson(gate));
  }
  object["gates"] = std::move(gates);
  boost::json::array alerts;
  for (const AlertRecord& alert : detail.alerts) {
    alerts.push_back(AlertToJson(alert));
  }
  object["alerts"] = std::move(alerts);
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

boost::json::object WorkspaceToJson(const WorkspaceRecord& workspace) {
  boost::json::object object;
  object["id"] = workspace.id;
  object["machine_id"] = workspace.machine_id;
  object["kind"] = workspace.kind;
  object["repo"] = workspace.repo;
  object["base_ref"] = workspace.base_ref;
  object["branch"] = workspace.branch;
  object["head_commit"] = workspace.head_commit;
  object["state"] = workspace.state;
  object["created_at_ms"] = workspace.created_at_ms;
  object["updated_at_ms"] = workspace.updated_at_ms;
  return object;
}

boost::json::object ManagedSessionToJson(const ManagedSessionRecord& session) {
  boost::json::object object;
  object["session_id"] = session.session_id;
  object["machine_id"] = session.machine_id;
  object["workspace_id"] = session.workspace_id;
  object["workspace"] = WorkspaceToJson(session.workspace);
  object["runtime"] = session.runtime;
  object["runtime_protocol_version"] = session.runtime_protocol_version;
  object["adapter"] = protocol::EffectiveAdapter(session.adapter);
  object["capabilities"] = protocol::SessionCapabilitiesToJson(
      protocol::EffectiveSessionCapabilities(session.adapter,
                                             session.capabilities));
  if (!session.resume_history_session_id.empty()) {
    object["resume_history_session_id"] = session.resume_history_session_id;
  }
  object["agent_name"] = session.agent_name;
  object["agent_version"] = session.agent_version;
  object["state"] = session.state;
  object["active_turn_id"] = session.active_turn_id;
  object["created_at_ms"] = session.created_at_ms;
  object["updated_at_ms"] = session.updated_at_ms;
  if (session.closed_at_ms.has_value()) {
    object["closed_at_ms"] = *session.closed_at_ms;
  } else {
    object["closed_at_ms"] = nullptr;
  }
  object["error_code"] = session.error_code;
  object["error_message"] = session.error_message;
  object["last_item_seq"] = session.last_item_seq;
  return object;
}

boost::json::object ManagedSessionTurnToJson(
    const ManagedSessionTurnRecord& turn) {
  boost::json::object object;
  object["session_id"] = turn.session_id;
  object["turn_id"] = turn.turn_id;
  object["seq"] = turn.seq;
  object["state"] = turn.state;
  object["stop_reason"] = turn.stop_reason;
  object["error_code"] = turn.error_code;
  object["error_message"] = turn.error_message;
  object["started_at_ms"] = turn.started_at_ms;
  if (turn.completed_at_ms.has_value()) {
    object["completed_at_ms"] = *turn.completed_at_ms;
  } else {
    object["completed_at_ms"] = nullptr;
  }
  return object;
}

boost::json::object ManagedSessionDetailToJson(
    const ManagedSessionDetail& detail) {
  boost::json::object object = ManagedSessionToJson(detail.session);
  boost::json::array turns;
  for (const ManagedSessionTurnRecord& turn : detail.turns) {
    turns.push_back(ManagedSessionTurnToJson(turn));
  }
  object["turns"] = std::move(turns);
  return object;
}

boost::json::object SessionItemRecordToJson(const SessionItemRecord& item) {
  boost::json::object object;
  object["session_id"] = item.session_id;
  object["item_id"] = item.item_id;
  object["item_seq"] = item.item_seq;
  object["turn_id"] = item.turn_id;
  object["kind"] = item.kind;
  object["payload"] = item.payload;
  object["completed"] = item.completed;
  object["truncated"] = item.truncated;
  object["outbox_seq"] = item.outbox_seq;
  object["created_at_ms"] = item.created_at_ms;
  object["updated_at_ms"] = item.updated_at_ms;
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

boost::json::object AlertToJson(const AlertRecord& alert) {
  boost::json::object object;
  object["id"] = alert.id;
  object["type"] = alert.type;
  object["state"] = alert.state;
  object["machine_id"] = alert.machine_id;
  object["session_id"] = alert.session_id;
  object["task_id"] = alert.task_id;
  object["branch"] = alert.branch;
  object["message"] = alert.message;
  object["details"] = alert.details;
  object["trigger_count"] = alert.trigger_count;
  object["first_triggered_at_ms"] = alert.first_triggered_at_ms;
  object["last_triggered_at_ms"] = alert.last_triggered_at_ms;
  if (alert.resolved_at_ms.has_value()) {
    object["resolved_at_ms"] = *alert.resolved_at_ms;
  } else {
    object["resolved_at_ms"] = nullptr;
  }
  return object;
}

Store::Store(boost::asio::io_context* io, std::string db_path,
             std::int64_t gate_ttl_ms, AlertConfig alert_config)
    : io_(io),
      db_path_(std::move(db_path)),
      gate_ttl_ms_(gate_ttl_ms),
      alert_config_(alert_config) {}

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
  if (!RecoverManagedSessionsOnStartup(error)) {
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
  std::string exec_error;
  if (version == 0) {
    if (!writer_db_.Exec(kSchemaSql, &exec_error)) {
      if (error != nullptr) {
        *error = "migration failed: " + exec_error;
      }
      return false;
    }
    return true;
  }
  for (std::int64_t current = version; current < kSchemaVersion;
       ++current) {
    const char* script = nullptr;
    if (current == 1) {
      script = kMigrationV1ToV2Sql;
    } else if (current == 2) {
      script = kMigrationV2ToV3Sql;
    } else if (current == 3) {
      script = kMigrationV3ToV4Sql;
    } else if (current == 4) {
      script = kMigrationV4ToV5Sql;
    } else if (current == 5) {
      script = kMigrationV5ToV6Sql;
    } else if (current == 6) {
      script = kMigrationV6ToV7Sql;
    } else if (current == 7) {
      script = kMigrationV7ToV8Sql;
    } else if (current == 8) {
      script = kMigrationV8ToV9Sql;
    } else if (current == 9) {
      script = kMigrationV9ToV10Sql;
    }
    if (script == nullptr || !writer_db_.Exec(script, &exec_error)) {
      if (error != nullptr) {
        *error = "migration failed: " +
                 (script == nullptr ? std::string("unknown schema version")
                                    : exec_error);
      }
      return false;
    }
  }
  return true;
}

bool Store::RecoverManagedSessionsOnStartup(std::string* error) {
  const std::int64_t now_ms = common::NowMillis();
  ErrorCode ec;
  if (!BeginTransaction(writer_db_.get(), &ec)) {
    if (error != nullptr) {
      *error = ec.message();
    }
    return false;
  }
  auto fail = [&](const ErrorCode& failure) {
    RollbackTransaction(writer_db_.get());
    if (error != nullptr) {
      *error = failure.message();
    }
    return false;
  };
  {
    SqliteStatement turns = PrepareOn(
        writer_db_.get(),
        "UPDATE managed_session_turns SET state = 'completed', "
        "stop_reason = 'runtime_lost', error_code = 'runtime_lost', "
        "error_message = 'hub restarted while session was live', "
        "completed_at_ms = ? WHERE state = 'running' AND session_id IN "
        "(SELECT session_id FROM managed_sessions WHERE state IN "
        "('provisioning', 'idle', 'running', 'waiting_gate'));",
        &ec);
    if (!turns) {
      return fail(ec);
    }
    turns.BindInt64(1, now_ms);
    if (!CheckStep(turns.Step(), SQLITE_DONE, &ec)) {
      return fail(ec);
    }
  }
  {
    SqliteStatement sessions = PrepareOn(
        writer_db_.get(),
        "UPDATE managed_sessions SET state = 'lost', active_turn_id = '', "
        "error_code = 'runtime_lost', error_message = 'hub restarted while "
        "session was live', updated_at_ms = ? WHERE state IN "
        "('provisioning', 'idle', 'running', 'waiting_gate');",
        &ec);
    if (!sessions) {
      return fail(ec);
    }
    sessions.BindInt64(1, now_ms);
    if (!CheckStep(sessions.Step(), SQLITE_DONE, &ec)) {
      return fail(ec);
    }
  }
  {
    SqliteStatement gates = PrepareOn(
        writer_db_.get(),
        "UPDATE gates SET state = 'denied', decided_by = 'expired', "
        "decided_at_ms = ? WHERE task_id = 0 AND state = 'pending';",
        &ec);
    if (!gates) {
      return fail(ec);
    }
    gates.BindInt64(1, now_ms);
    if (!CheckStep(gates.Step(), SQLITE_DONE, &ec)) {
      return fail(ec);
    }
  }
  {
    SqliteStatement workspaces = PrepareOn(
        writer_db_.get(),
        "UPDATE workspaces SET state = 'failed', updated_at_ms = ? "
        "WHERE state = 'provisioning';",
        &ec);
    if (!workspaces) {
      return fail(ec);
    }
    workspaces.BindInt64(1, now_ms);
    if (!CheckStep(workspaces.Step(), SQLITE_DONE, &ec)) {
      return fail(ec);
    }
  }
  if (!CommitTransaction(writer_db_.get(), &ec)) {
    return fail(ec);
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
  std::string repositories_json =
      protocol::SerializeJson(RepositoriesToJsonArray(hello.repositories));
  std::string runtimes_json =
      protocol::SerializeJson(RuntimesToJsonArray(hello.runtimes));
  std::string token_hash_hex = token_hash.ToHex();

  DbOp op;
  op.run = [hello, token_hash_hex = std::move(token_hash_hex),
            capabilities_json = std::move(capabilities_json),
            repositories_json = std::move(repositories_json),
            runtimes_json = std::move(runtimes_json),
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
        "worker_version, capabilities_json, repositories_json, "
        "runtimes_json, token_hash, revoked, first_seen_ms, last_seen_ms) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, 0, ?, ?) "
        "ON CONFLICT(machine_id) DO UPDATE SET display_name = "
        "excluded.display_name, os = excluded.os, arch = excluded.arch, "
        "worker_version = excluded.worker_version, "
        "capabilities_json = excluded.capabilities_json, "
        "repositories_json = excluded.repositories_json, "
        "runtimes_json = excluded.runtimes_json, "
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
    stmt.BindText(7, repositories_json);
    stmt.BindText(8, runtimes_json);
    stmt.BindText(9, token_hash_hex);
    stmt.BindInt64(10, now_ms);
    stmt.BindInt64(11, now_ms);
    if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
      return ec;
    }
    if (!ResolveAlertByKey(db, "heartbeat_lost",
                           "machine:" + hello.machine_id, now_ms, &ec)) {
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
    if (!ResolveAlertByKey(db, "heartbeat_lost",
                           "machine:" + machine_id, seen_ms, &ec)) {
      return ec;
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
  op.run = [this, machine_id, events = std::move(events), received_at_ms,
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
      result->delivered_agent_messages.clear();
      return error;
    };

    for (protocol::IncomingEvent& event : events) {
      // Ensure the session row exists before the event references it.
      {
        const char* initial_state =
            event.event_type == "session_shutdown" ? "ended" : "active";
        SqliteStatement session_stmt = PrepareOn(
            db,
            "INSERT INTO sessions (machine_id, session_id, state, "
            "last_event_ms, acked_seq) VALUES (?, ?, ?, NULL, 0) "
            "ON CONFLICT(machine_id, session_id) DO NOTHING;",
            &ec);
        if (!session_stmt) {
          return fail(ec);
        }
        session_stmt.BindText(1, machine_id);
        session_stmt.BindText(2, event.session_id);
        session_stmt.BindText(3, initial_state);
        if (!CheckStep(session_stmt.Step(), SQLITE_DONE, &ec)) {
          return fail(ec);
        }
      }

      // The session cursor is a high-water mark: retries and replays at or
      // below it stay acknowledged and deduped even after retention prunes
      // the stored event rows.
      std::int64_t session_acked_seq = 0;
      {
        SqliteStatement ack_stmt = PrepareOn(
            db,
            "SELECT acked_seq FROM sessions WHERE machine_id = ? AND "
            "session_id = ?;",
            &ec);
        if (!ack_stmt) {
          return fail(ec);
        }
        ack_stmt.BindText(1, machine_id);
        ack_stmt.BindText(2, event.session_id);
        const int rc = ack_stmt.Step();
        if (rc != SQLITE_ROW) {
          return fail(SqlError(rc));
        }
        session_acked_seq = ack_stmt.ColumnInt64(0);
      }
      if (std::find(touched_sessions.begin(), touched_sessions.end(),
                    event.session_id) == touched_sessions.end()) {
        touched_sessions.push_back(event.session_id);
      }
      if (event.seq <= session_acked_seq) {
        continue;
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
        const std::string session_key =
            SessionAlertKey(machine_id, event.session_id);
        if (!ResolveAlertByKey(db, "session_stuck", session_key,
                               received_at_ms, &ec)) {
          return fail(ec);
        }
        if (event.event_type == "agent_message" &&
            event.payload.is_object()) {
          const boost::json::object& payload = event.payload.as_object();
          std::int64_t message_id = 0;
          if (ReadJsonInt64(payload, "message_id", &message_id) &&
              message_id > 0) {
            SqliteStatement delivered_stmt = PrepareOn(
                db,
                "UPDATE agent_messages SET state = 'delivered', "
                "delivered_at_ms = ? WHERE id = ? AND to_machine_id = ? "
                "AND to_session_id = ? AND state = 'queued';",
                &ec);
            if (!delivered_stmt) {
              return fail(ec);
            }
            delivered_stmt.BindInt64(1, received_at_ms);
            delivered_stmt.BindInt64(2, message_id);
            delivered_stmt.BindText(3, machine_id);
            delivered_stmt.BindText(4, event.session_id);
            if (!CheckStep(delivered_stmt.Step(), SQLITE_DONE, &ec)) {
              return fail(ec);
            }
            if (sqlite3_changes(db) > 0) {
              result->delivered_agent_messages.push_back(message_id);
            }
          }
        }
        if (event.event_type == "usage") {
          std::int64_t tokens = 0;
          if (UsageTokensFromPayload(event.payload, &tokens)) {
            SqliteStatement token_stmt = PrepareOn(
                db,
                "UPDATE sessions SET reported_tokens = reported_tokens + ? "
                "WHERE machine_id = ? AND session_id = ? "
                "RETURNING reported_tokens;",
                &ec);
            if (!token_stmt) {
              return fail(ec);
            }
            token_stmt.BindInt64(1, tokens);
            token_stmt.BindText(2, machine_id);
            token_stmt.BindText(3, event.session_id);
            const int token_rc = token_stmt.Step();
            if (token_rc != SQLITE_ROW) {
              return fail(SqlError(token_rc == SQLITE_DONE ? SQLITE_ERROR
                                                           : token_rc));
            }
            const std::int64_t reported_tokens =
                token_stmt.ColumnInt64(0);
            if (reported_tokens > alert_config_.token_budget_tokens) {
              TaskRecord task;
              bool task_found = false;
              if (!LoadLatestTaskForSession(db, machine_id,
                                            event.session_id, &task,
                                            &task_found, &ec)) {
                return fail(ec);
              }
              AlertTrigger trigger;
              trigger.type = "token_budget_exceeded";
              trigger.dedupe_key = session_key;
              trigger.machine_id = machine_id;
              trigger.session_id = event.session_id;
              trigger.task_id = task_found ? task.id : 0;
              trigger.branch = task_found ? task.branch : std::string();
              trigger.message =
                  "reported token usage exceeds the configured budget";
              trigger.increment_existing = true;
              boost::json::object details;
              details["token_budget_tokens"] =
                  alert_config_.token_budget_tokens;
              details["reported_tokens"] = reported_tokens;
              details["event_tokens"] = tokens;
              details["event_seq"] = event.seq;
              trigger.details = std::move(details);
              if (!TriggerAlert(db, trigger, received_at_ms, &ec)) {
                return fail(ec);
              }
            }
          }
        } else if (event.event_type == "branch_progress" &&
                   event.payload.is_object()) {
          const boost::json::object& payload = event.payload.as_object();
          std::int64_t task_id = 0;
          if (ReadJsonInt64(payload, "task_id", &task_id) && task_id > 0) {
            TaskRecord task;
            bool task_found = false;
            if (!LoadTaskById(db, task_id, &task, &task_found, &ec)) {
              return fail(ec);
            }
            if (task_found) {
              const std::string dedupe_key =
                  "task:" + std::to_string(task.id);
              const std::string observed_branch =
                  ReadJsonStringOrEmpty(payload, "branch");
              const std::string observed_repo =
                  ReadJsonStringOrEmpty(payload, "repo");
              const bool drift =
                  observed_branch != task.branch ||
                  (!observed_repo.empty() && observed_repo != task.repo);
              if (drift) {
                AlertTrigger trigger;
                trigger.type = "branch_drift";
                trigger.dedupe_key = dedupe_key;
                trigger.machine_id = machine_id;
                trigger.session_id = event.session_id;
                trigger.task_id = task.id;
                trigger.branch = observed_branch;
                trigger.message =
                    "task branch progress differs from the assigned branch";
                trigger.increment_existing = true;
                boost::json::object details;
                details["source"] = "branch_progress";
                details["task_id"] = task.id;
                details["expected_repo"] = task.repo;
                details["observed_repo"] = observed_repo;
                details["expected_branch"] = task.branch;
                details["observed_branch"] = observed_branch;
                const std::string head =
                    ReadJsonStringOrEmpty(payload, "head_commit");
                if (!head.empty()) {
                  details["head_commit"] = head;
                }
                const std::string previous =
                    ReadJsonStringOrEmpty(payload, "previous_head");
                if (!previous.empty()) {
                  details["previous_head"] = previous;
                }
                const std::string phase =
                    ReadJsonStringOrEmpty(payload, "phase");
                if (!phase.empty()) {
                  details["phase"] = phase;
                }
                const boost::json::value* changed =
                    payload.if_contains("changed");
                if (changed != nullptr && changed->is_bool()) {
                  details["changed"] = changed->get_bool();
                }
                trigger.details = std::move(details);
                if (!TriggerAlert(db, trigger, received_at_ms, &ec)) {
                  return fail(ec);
                }
              } else if (!ResolveAlertByKey(db, "branch_drift", dedupe_key,
                                            received_at_ms, &ec)) {
                return fail(ec);
              }
            }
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

      // Accepted events advance the session cursor and last event time.
      // Replays at or below the previous cursor were skipped above.
      {
        SqliteStatement update_stmt = PrepareOn(
            db,
            "UPDATE sessions SET "
            "last_event_ms = MAX(COALESCE(last_event_ms, 0), ?1), "
            "acked_seq = MAX(acked_seq, ?2), "
            "state = CASE "
            "WHEN ?3 = 'session_shutdown' AND ?4 THEN 'ended' "
            "WHEN ?3 = 'session_start' AND ?4 THEN 'active' "
            "WHEN state = '' THEN 'active' "
            "ELSE state END "
            "WHERE machine_id = ?5 AND session_id = ?6;",
            &ec);
        if (!update_stmt) {
          return fail(ec);
        }
        update_stmt.BindInt64(1, received_at_ms);
        update_stmt.BindInt64(2, event.seq);
        update_stmt.BindText(3, event.event_type);
        update_stmt.BindInt64(4, inserted ? 1 : 0);
        update_stmt.BindText(5, machine_id);
        update_stmt.BindText(6, event.session_id);
        if (!CheckStep(update_stmt.Step(), SQLITE_DONE, &ec)) {
          return fail(ec);
        }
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
          "'git', ?, '', 'ended', NULL, 0) ON CONFLICT(machine_id, "
          "session_id) DO NOTHING;",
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
      if ((event_type == "git_push_rejected" ||
           event_type == "git_push_accepted") &&
          result->event.payload.is_object()) {
        const boost::json::object& hook_payload =
            result->event.payload.as_object();
        const std::string hook_repo =
            ReadJsonStringOrEmpty(hook_payload, "repo");
        const std::string hook_ref =
            ReadJsonStringOrEmpty(hook_payload, "ref");
        if (!hook_repo.empty() && !hook_ref.empty()) {
          const std::string dedupe_key =
              "ref:" + hook_repo + "|" + hook_ref;
          if (event_type == "git_push_accepted") {
            if (!ResolveAlertByKey(db, "branch_drift", dedupe_key,
                                   received_at_ms, &ec)) {
              return fail(ec);
            }
          } else {
            const std::string reason =
                ReadJsonStringOrEmpty(hook_payload, "reason");
            if (reason == "branch_convention" ||
                reason == "non_fast_forward") {
              std::int64_t task_id = 0;
              ReadJsonInt64(hook_payload, "task_id", &task_id);
              AlertTrigger trigger;
              trigger.type = "branch_drift";
              trigger.dedupe_key = dedupe_key;
              trigger.machine_id =
                  ReadJsonStringOrEmpty(hook_payload, "machine_id");
              trigger.session_id = session_id;
              trigger.task_id = task_id;
              trigger.branch =
                  ReadJsonStringOrEmpty(hook_payload, "branch");
              trigger.message =
                  reason == "non_fast_forward"
                      ? "hub git hook rejected a non-fast-forward push"
                      : "hub git hook rejected a branch outside the "
                        "convention";
              trigger.increment_existing = true;
              boost::json::object details;
              details["source"] = "git_hook";
              details["repo"] = hook_repo;
              details["ref"] = hook_ref;
              details["branch"] = trigger.branch;
              details["outcome"] =
                  ReadJsonStringOrEmpty(hook_payload, "outcome");
              details["reason"] = reason;
              const std::string old_commit =
                  ReadJsonStringOrEmpty(hook_payload, "old_commit");
              if (!old_commit.empty()) {
                details["old_commit"] = old_commit;
              }
              const std::string new_commit =
                  ReadJsonStringOrEmpty(hook_payload, "new_commit");
              if (!new_commit.empty()) {
                details["new_commit"] = new_commit;
              }
              trigger.details = std::move(details);
              if (!TriggerAlert(db, trigger, received_at_ms, &ec)) {
                return fail(ec);
              }
            }
          }
        }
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
  const std::int64_t online_threshold_ms = alert_config_.heartbeat_lost_ms;
  SubmitSnapshot(
      [now_ms, online_threshold_ms](SqliteConnection* db) {
        return QueryRows(
            db,
            "SELECT machine_id, display_name, os, arch, worker_version, "
            "capabilities_json, revoked, first_seen_ms, last_seen_ms, "
            "repositories_json, runtimes_json "
            "FROM machines ORDER BY machine_id;",
            [](SqliteStatement&) {},
            [now_ms, online_threshold_ms](
                SqliteStatement& stmt) -> boost::json::value {
              boost::json::object object;
              const std::int64_t last_seen_ms = stmt.ColumnInt64(8);
              object["machine_id"] = stmt.ColumnText(0);
              object["display_name"] = stmt.ColumnText(1);
              object["os"] = stmt.ColumnText(2);
              object["arch"] = stmt.ColumnText(3);
              object["worker_version"] = stmt.ColumnText(4);
              object["capabilities"] = ParseStoredJson(stmt.ColumnText(5));
              object["repositories"] = ParseStoredJson(stmt.ColumnText(9));
              object["runtimes"] = ParseStoredJson(stmt.ColumnText(10));
              object["revoked"] = stmt.ColumnInt64(6) != 0;
              object["first_seen_ms"] = stmt.ColumnInt64(7);
              object["last_seen_ms"] = last_seen_ms;
              object["online"] =
                  (now_ms - last_seen_ms) <= online_threshold_ms;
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
            "SELECT s.machine_id, s.session_id, s.runtime, s.label, "
            "s.working_dir, s.state, s.last_event_ms, s.acked_seq, "
            "COALESCE((SELECT t.execution_mode FROM tasks t "
            "WHERE t.owner_machine = s.machine_id "
            "AND t.owner_session = s.session_id "
            "ORDER BY t.id DESC LIMIT 1), '') "
            "FROM sessions s ORDER BY s.machine_id, s.session_id;",
            [](SqliteStatement&) {},
            [](SqliteStatement& stmt) -> boost::json::value {
              boost::json::object object;
              const std::string machine_id = stmt.ColumnText(0);
              object["machine_id"] = machine_id;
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
              const std::string task_mode = stmt.ColumnText(8);
              std::string adapter(protocol::kAdapterExternalAttach);
              if (machine_id == kGitHookSyntheticMachine) {
                adapter = std::string(protocol::kAdapterHubInternal);
              } else if (task_mode == protocol::kExecutionModeLaunch) {
                adapter = std::string(protocol::kAdapterCliLaunch);
              }
              object["adapter"] = adapter;
              object["capabilities"] = protocol::SessionCapabilitiesToJson(
                  protocol::DefaultSessionCapabilities(adapter));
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
            "SELECT t.id, t.title, t.goal, t.repo, t.base_ref, t.branch, "
            "t.required_capabilities_json, t.path_scope_json, t.state, "
            "t.owner_machine, t.owner_session, t.created_at_ms, "
            "t.updated_at_ms, t.execution_mode, t.pull_request_json, "
            "COALESCE(ms.state, ''), COALESCE(w.state, '') "
            "FROM tasks t "
            "LEFT JOIN managed_sessions ms ON ms.session_id = t.owner_session "
            "LEFT JOIN workspaces w ON w.id = ms.workspace_id "
            "ORDER BY t.id DESC;",
            [](SqliteStatement&) {},
            [](SqliteStatement& stmt) -> boost::json::value {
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
              task.execution_mode = stmt.ColumnText(13);
              task.pull_request =
                  ParseStoredPullRequest(stmt.ColumnText(14));
              boost::json::object object = TaskToJson(task);
              object["session_state"] = stmt.ColumnText(15);
              object["workspace_state"] = stmt.ColumnText(16);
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

void Store::SnapshotAlertsAsync(int limit, SnapshotCompletion complete) {
  const int clamped = std::clamp(limit, 1, kMaxAlertSnapshotLimit);
  SubmitSnapshot(
      [clamped](SqliteConnection* db) {
        return QueryRows(
            db,
            AlertSelectSql(
                "FROM alerts ORDER BY "
                "CASE WHEN state = 'active' THEN 0 ELSE 1 END, "
                "last_triggered_at_ms DESC, id DESC LIMIT ?;"),
            [clamped](SqliteStatement& stmt) { stmt.BindInt64(1, clamped); },
            [](SqliteStatement& stmt) -> boost::json::value {
              return boost::json::value(AlertToJson(ReadAlertRow(stmt)));
            });
      },
      std::move(complete));
}

void Store::SnapshotAgentMessagesAsync(SnapshotCompletion complete) {
  SubmitSnapshot(
      [](SqliteConnection* db) {
        return QueryRows(
            db,
            AgentMessageSelectSql(
                "FROM agent_messages ORDER BY id DESC LIMIT 500;"),
            [](SqliteStatement&) {},
            [](SqliteStatement& stmt) -> boost::json::value {
              return boost::json::value(
                  protocol::AgentMessageToJson(ReadAgentMessageRow(stmt)));
            });
      },
      std::move(complete));
}

void Store::GetMachineAsync(std::string machine_id,
                            ResultCompletion<MachineRecord> complete) {
  SubmitDb<MachineRecord>(
      [machine_id = std::move(machine_id)](sqlite3* db) {
        ErrorCode ec;
        SqliteStatement stmt = PrepareOn(
            db,
            "SELECT machine_id, display_name, os, arch, worker_version, "
            "capabilities_json, repositories_json, runtimes_json, revoked, "
            "first_seen_ms, last_seen_ms FROM machines "
            "WHERE machine_id = ?;",
            &ec);
        if (!stmt) {
          return common::Result<MachineRecord>::Failure(ec.message());
        }
        stmt.BindText(1, machine_id);
        const int rc = stmt.Step();
        if (rc == SQLITE_DONE) {
          return common::Result<MachineRecord>::Failure(
              "machine_not_found", "machine not found");
        }
        if (rc != SQLITE_ROW) {
          return common::Result<MachineRecord>::Failure(SqlError(rc).message());
        }
        MachineRecord record;
        record.machine_id = stmt.ColumnText(0);
        record.display_name = stmt.ColumnText(1);
        record.os = stmt.ColumnText(2);
        record.arch = stmt.ColumnText(3);
        record.worker_version = stmt.ColumnText(4);
        record.capabilities = ParseStringList(stmt.ColumnText(5));
        record.repositories = ParseStoredRepositories(stmt.ColumnText(6));
        record.runtimes = ParseStoredRuntimes(stmt.ColumnText(7));
        record.revoked = stmt.ColumnInt64(8) != 0;
        record.first_seen_ms = stmt.ColumnInt64(9);
        record.last_seen_ms = stmt.ColumnInt64(10);
        return common::Result<MachineRecord>::Success(std::move(record));
      },
      std::move(complete));
}

void Store::SnapshotManagedSessionsAsync(SnapshotCompletion complete) {
  SubmitSnapshot(
      [](SqliteConnection* db) {
        return QueryRows(
            db,
            "SELECT ms.session_id, ms.machine_id, ms.connection_id, "
            "ms.workspace_id, ms.runtime, ms.runtime_protocol_version, "
            "ms.agent_name, ms.agent_version, ms.state, ms.active_turn_id, "
            "ms.created_at_ms, ms.updated_at_ms, ms.closed_at_ms, "
            "ms.error_code, ms.error_message, w.machine_id, w.kind, "
            "w.repo, w.base_ref, w.branch, w.head_commit, w.state, "
            "w.created_at_ms, w.updated_at_ms, (SELECT COALESCE(MAX(si.item_seq), "
            "0) FROM session_items si WHERE si.session_id = ms.session_id), "
            "ms.adapter, ms.capabilities_json, ms.resume_history_session_id "
            "FROM managed_sessions ms JOIN workspaces w "
            "ON w.id = ms.workspace_id ORDER BY ms.created_at_ms, ms.session_id;",
            [](SqliteStatement&) {},
            [](SqliteStatement& stmt) -> boost::json::value {
              ManagedSessionRecord record;
              record.session_id = stmt.ColumnText(0);
              record.machine_id = stmt.ColumnText(1);
              record.connection_id = stmt.ColumnText(2);
              record.workspace_id = stmt.ColumnInt64(3);
              record.runtime = stmt.ColumnText(4);
              record.runtime_protocol_version =
                  static_cast<int>(stmt.ColumnInt64(5));
              record.agent_name = stmt.ColumnText(6);
              record.agent_version = stmt.ColumnText(7);
              record.state = stmt.ColumnText(8);
              record.active_turn_id = stmt.ColumnText(9);
              record.created_at_ms = stmt.ColumnInt64(10);
              record.updated_at_ms = stmt.ColumnInt64(11);
              if (!stmt.IsNull(12)) {
                record.closed_at_ms = stmt.ColumnInt64(12);
              }
              record.error_code = stmt.ColumnText(13);
              record.error_message = stmt.ColumnText(14);
              WorkspaceRecord workspace;
              workspace.id = record.workspace_id;
              workspace.machine_id = stmt.ColumnText(15);
              workspace.kind = stmt.ColumnText(16);
              workspace.repo = stmt.ColumnText(17);
              workspace.base_ref = stmt.ColumnText(18);
              workspace.branch = stmt.ColumnText(19);
              workspace.head_commit = stmt.ColumnText(20);
              workspace.state = stmt.ColumnText(21);
              workspace.created_at_ms = stmt.ColumnInt64(22);
              workspace.updated_at_ms = stmt.ColumnInt64(23);
              record.last_item_seq = stmt.ColumnInt64(24);
              record.adapter = stmt.ColumnText(25);
              record.capabilities =
                  ParseStoredSessionCapabilities(stmt.ColumnText(26));
              record.resume_history_session_id = stmt.ColumnText(27);
              record.workspace = std::move(workspace);
              return boost::json::value(ManagedSessionToJson(record));
            });
      },
      std::move(complete));
}

void Store::GetManagedSessionAsync(
    std::string session_id, ResultCompletion<ManagedSessionDetail> complete) {
  SubmitDb<ManagedSessionDetail>(
      [session_id = std::move(session_id)](sqlite3* db) {
        ErrorCode ec;
        ManagedSessionRecord session;
        bool found = false;
        if (!LoadManagedSessionById(db, session_id, &session, &found, &ec)) {
          return common::Result<ManagedSessionDetail>::Failure(ec.message());
        }
        if (!found) {
          return common::Result<ManagedSessionDetail>::Failure(
              "session_not_found", "managed session not found");
        }
        ManagedSessionDetail detail;
        detail.session = std::move(session);
        if (!LoadManagedSessionTurns(db, session_id, &detail.turns, &ec)) {
          return common::Result<ManagedSessionDetail>::Failure(ec.message());
        }
        return common::Result<ManagedSessionDetail>::Success(
            std::move(detail));
      },
      std::move(complete));
}

void Store::CreateManagedSessionProvisioningAsync(
    CreateManagedSessionInput input,
    ResultCompletion<ManagedSessionRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<ManagedSessionRecord>(
      [input = std::move(input), now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        {
          SqliteStatement machine_stmt = PrepareOn(
              db, "SELECT 1 FROM machines WHERE machine_id = ?;", &ec);
          if (!machine_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          machine_stmt.BindText(1, input.machine_id);
          const int rc = machine_stmt.Step();
          if (rc == SQLITE_DONE) {
            return RollbackBusinessFailure<ManagedSessionRecord>(
                db, "machine_not_found", "machine not found");
          }
          if (rc != SQLITE_ROW) {
            return RollbackDbFailure<ManagedSessionRecord>(
                db, SqlError(rc).message());
          }
        }
        if (!input.resume_history_session_id.empty()) {
          auto has_active = [&](std::string_view sql) -> common::Result<bool> {
            SqliteStatement stmt = PrepareOn(db, sql, &ec);
            if (!stmt) {
              return common::Result<bool>::Failure(ec.message());
            }
            stmt.BindText(1, input.machine_id);
            stmt.BindText(2, input.resume_history_session_id);
            const int rc = stmt.Step();
            if (rc == SQLITE_ROW) {
              return common::Result<bool>::Success(true);
            }
            if (rc == SQLITE_DONE) {
              return common::Result<bool>::Success(false);
            }
            return common::Result<bool>::Failure(SqlError(rc).message());
          };
          auto observed_active = has_active(
              "SELECT 1 FROM sessions WHERE machine_id = ? AND session_id = ? "
              "AND state = 'active' LIMIT 1;");
          if (!observed_active.ok()) {
            return RollbackDbFailure<ManagedSessionRecord>(
                db, observed_active.error());
          }
          if (observed_active.value()) {
            return RollbackBusinessFailure<ManagedSessionRecord>(
                db, "history_session_active",
                "history session is active in an observed session");
          }
          auto managed_active = has_active(
              "SELECT 1 FROM managed_sessions WHERE machine_id = ? AND "
              "resume_history_session_id = ? AND state IN "
              "('provisioning', 'idle', 'running', 'waiting_gate') "
              "LIMIT 1;");
          if (!managed_active.ok()) {
            return RollbackDbFailure<ManagedSessionRecord>(
                db, managed_active.error());
          }
          if (managed_active.value()) {
            return RollbackBusinessFailure<ManagedSessionRecord>(
                db, "history_session_active",
                "history session is already attached to an active managed "
                "session");
          }
        }
        {
          SqliteStatement ws_stmt = PrepareOn(
              db,
              "INSERT INTO workspaces (machine_id, kind, repo, base_ref, "
              "branch, head_commit, state, created_at_ms, updated_at_ms) "
              "VALUES (?, ?, ?, ?, '', '', 'provisioning', ?, ?);",
              &ec);
          if (!ws_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          ws_stmt.BindText(1, input.machine_id);
          ws_stmt.BindText(2, input.workspace_kind);
          ws_stmt.BindText(3, input.repo);
          ws_stmt.BindText(4, input.base_ref);
          ws_stmt.BindInt64(5, now_ms);
          ws_stmt.BindInt64(6, now_ms);
          if (!CheckStep(ws_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
        }
        const std::int64_t workspace_id = sqlite3_last_insert_rowid(db);
        {
          SqliteStatement session_stmt = PrepareOn(
              db,
              "INSERT INTO managed_sessions (session_id, machine_id, "
              "connection_id, workspace_id, runtime, "
              "runtime_protocol_version, adapter, capabilities_json, "
              "resume_history_session_id, agent_name, agent_version, state, "
              "active_turn_id, created_at_ms, updated_at_ms, closed_at_ms, "
              "error_code, error_message) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, "
              "'', '', 'provisioning', '', ?, ?, NULL, '', '');",
              &ec);
          if (!session_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          session_stmt.BindText(1, input.session_id);
          session_stmt.BindText(2, input.machine_id);
          session_stmt.BindText(3, input.connection_id);
          session_stmt.BindInt64(4, workspace_id);
          session_stmt.BindText(5, input.runtime);
          session_stmt.BindInt64(6, input.runtime_protocol_version);
          session_stmt.BindText(
              7, protocol::EffectiveAdapter(input.adapter));
          session_stmt.BindText(
              8, SessionCapabilitiesToStoredJson(input.capabilities));
          session_stmt.BindText(9, input.resume_history_session_id);
          session_stmt.BindInt64(10, now_ms);
          session_stmt.BindInt64(11, now_ms);
          if (!CheckStep(session_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        ManagedSessionRecord record;
        bool found = false;
        if (!LoadManagedSessionById(db, input.session_id, &record, &found,
                                    &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        if (!found) {
          return common::Result<ManagedSessionRecord>::Failure(
              "session_not_found", "created session not found");
        }
        return common::Result<ManagedSessionRecord>::Success(
            std::move(record));
      },
      std::move(complete));
}

void Store::CompleteManagedSessionProvisioningAsync(
    CompleteManagedSessionInput input,
    ResultCompletion<ManagedSessionRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<ManagedSessionRecord>(
      [input = std::move(input), now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        ManagedSessionRecord session;
        bool found = false;
        if (!LoadManagedSessionById(db, input.session_id, &session, &found,
                                    &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<ManagedSessionRecord>(
              db, "session_not_found", "managed session not found");
        }
        if (session.state != "provisioning") {
          return RollbackBusinessFailure<ManagedSessionRecord>(
              db, "invalid_state", "session is " + session.state);
        }
        {
          SqliteStatement ws_stmt = PrepareOn(
              db,
              "UPDATE workspaces SET branch = ?, head_commit = ?, "
              "state = 'ready', updated_at_ms = ? WHERE id = ?;",
              &ec);
          if (!ws_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          ws_stmt.BindText(1, input.branch);
          ws_stmt.BindText(2, input.head_commit);
          ws_stmt.BindInt64(3, now_ms);
          ws_stmt.BindInt64(4, session.workspace_id);
          if (!CheckStep(ws_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
        }
        {
          SqliteStatement session_stmt = PrepareOn(
              db,
              "UPDATE managed_sessions SET state = 'idle', "
              "runtime_protocol_version = ?, agent_name = ?, "
              "agent_version = ?, error_code = '', error_message = '', "
              "updated_at_ms = ? WHERE session_id = ? AND "
              "state = 'provisioning';",
              &ec);
          if (!session_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          session_stmt.BindInt64(1, input.runtime_protocol_version);
          session_stmt.BindText(2, input.agent_name);
          session_stmt.BindText(3, input.agent_version);
          session_stmt.BindInt64(4, now_ms);
          session_stmt.BindText(5, input.session_id);
          if (!CheckStep(session_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        ManagedSessionRecord record;
        if (!LoadManagedSessionById(db, input.session_id, &record, &found,
                                    &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        if (!found) {
          return common::Result<ManagedSessionRecord>::Failure(
              "session_not_found", "updated session not found");
        }
        return common::Result<ManagedSessionRecord>::Success(
            std::move(record));
      },
      std::move(complete));
}

void Store::FailManagedSessionProvisioningAsync(
    std::string session_id, std::string error_code,
    std::string error_message,
    ResultCompletion<ManagedSessionRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<ManagedSessionRecord>(
      [session_id = std::move(session_id), error_code = std::move(error_code),
       error_message = std::move(error_message),
       now_ms](sqlite3* db) mutable {
        if (error_code.empty()) {
          error_code = "provisioning_failed";
        }
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        ManagedSessionRecord session;
        bool found = false;
        if (!LoadManagedSessionById(db, session_id, &session, &found, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<ManagedSessionRecord>(
              db, "session_not_found", "managed session not found");
        }
        if (session.state != "provisioning") {
          return common::Result<ManagedSessionRecord>::Failure(
              "invalid_state", "session is " + session.state);
        }
        {
          SqliteStatement ws_stmt = PrepareOn(
              db,
              "UPDATE workspaces SET state = 'failed', updated_at_ms = ? "
              "WHERE id = ?;",
              &ec);
          if (!ws_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          ws_stmt.BindInt64(1, now_ms);
          ws_stmt.BindInt64(2, session.workspace_id);
          if (!CheckStep(ws_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
        }
        {
          SqliteStatement session_stmt = PrepareOn(
              db,
              "UPDATE managed_sessions SET state = 'failed', error_code = ?, "
              "error_message = ?, updated_at_ms = ? WHERE session_id = ?;",
              &ec);
          if (!session_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          session_stmt.BindText(1, error_code);
          session_stmt.BindText(2, error_message);
          session_stmt.BindInt64(3, now_ms);
          session_stmt.BindText(4, session_id);
          if (!CheckStep(session_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        ManagedSessionRecord record;
        if (!LoadManagedSessionById(db, session_id, &record, &found, &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        if (!found) {
          return common::Result<ManagedSessionRecord>::Failure(
              "session_not_found", "failed session not found");
        }
        return common::Result<ManagedSessionRecord>::Success(
            std::move(record));
      },
      std::move(complete));
}

void Store::StartManagedTurnAsync(
    std::string session_id,
    ResultCompletion<ManagedSessionTurnRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<ManagedSessionTurnRecord>(
      [session_id = std::move(session_id), now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<ManagedSessionTurnRecord>::Failure(
              ec.message());
        }
        ManagedSessionRecord session;
        bool found = false;
        if (!LoadManagedSessionById(db, session_id, &session, &found, &ec)) {
          return RollbackDbFailure<ManagedSessionTurnRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<ManagedSessionTurnRecord>(
              db, "session_not_found", "managed session not found");
        }
        if (session.state == "running" || session.state == "waiting_gate" ||
            !session.active_turn_id.empty()) {
          return RollbackBusinessFailure<ManagedSessionTurnRecord>(
              db, "session_busy", "session already has an active turn");
        }
        if (session.state != "idle") {
          return RollbackBusinessFailure<ManagedSessionTurnRecord>(
              db, "invalid_state", "session is " + session.state);
        }
        std::int64_t next_seq = 1;
        {
          SqliteStatement seq_stmt = PrepareOn(
              db,
              "SELECT COALESCE(MAX(seq), 0) + 1 FROM managed_session_turns "
              "WHERE session_id = ?;",
              &ec);
          if (!seq_stmt) {
            return RollbackDbFailure<ManagedSessionTurnRecord>(db,
                                                               ec.message());
          }
          seq_stmt.BindText(1, session_id);
          const int rc = seq_stmt.Step();
          if (rc != SQLITE_ROW) {
            return RollbackDbFailure<ManagedSessionTurnRecord>(
                db, SqlError(rc).message());
          }
          next_seq = seq_stmt.ColumnInt64(0);
        }
        const std::string turn_id = "turn-" + std::to_string(next_seq);
        {
          SqliteStatement insert_stmt = PrepareOn(
              db,
              "INSERT INTO managed_session_turns (session_id, turn_id, seq, "
              "state, stop_reason, error_code, error_message, "
              "started_at_ms, completed_at_ms) VALUES (?, ?, ?, 'running', "
              "'', '', '', ?, NULL);",
              &ec);
          if (!insert_stmt) {
            return RollbackDbFailure<ManagedSessionTurnRecord>(db,
                                                               ec.message());
          }
          insert_stmt.BindText(1, session_id);
          insert_stmt.BindText(2, turn_id);
          insert_stmt.BindInt64(3, next_seq);
          insert_stmt.BindInt64(4, now_ms);
          if (!CheckStep(insert_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionTurnRecord>(db,
                                                               ec.message());
          }
        }
        {
          SqliteStatement session_stmt = PrepareOn(
              db,
              "UPDATE managed_sessions SET state = 'running', "
              "active_turn_id = ?, updated_at_ms = ?, error_code = '', "
              "error_message = '' WHERE session_id = ? AND state = 'idle' "
              "AND active_turn_id = '';",
              &ec);
          if (!session_stmt) {
            return RollbackDbFailure<ManagedSessionTurnRecord>(db,
                                                               ec.message());
          }
          session_stmt.BindText(1, turn_id);
          session_stmt.BindInt64(2, now_ms);
          session_stmt.BindText(3, session_id);
          if (!CheckStep(session_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionTurnRecord>(db,
                                                               ec.message());
          }
          if (sqlite3_changes(db) != 1) {
            return RollbackBusinessFailure<ManagedSessionTurnRecord>(
                db, "session_busy", "session state changed");
          }
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<ManagedSessionTurnRecord>(db, ec.message());
        }
        ManagedSessionTurnRecord turn;
        turn.session_id = session_id;
        turn.turn_id = turn_id;
        turn.seq = next_seq;
        turn.state = "running";
        turn.started_at_ms = now_ms;
        return common::Result<ManagedSessionTurnRecord>::Success(
            std::move(turn));
      },
      std::move(complete));
}

void Store::AbortManagedTurnStartAsync(
    std::string session_id, std::string turn_id, std::string error_code,
    std::string error_message,
    ResultCompletion<ManagedSessionRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<ManagedSessionRecord>(
      [session_id = std::move(session_id), turn_id = std::move(turn_id),
       error_code = std::move(error_code),
       error_message = std::move(error_message),
       now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        ManagedSessionRecord session;
        bool found = false;
        if (!LoadManagedSessionById(db, session_id, &session, &found, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<ManagedSessionRecord>(
              db, "session_not_found", "managed session not found");
        }
        if (session.active_turn_id != turn_id) {
          return RollbackBusinessFailure<ManagedSessionRecord>(
              db, "invalid_state", "turn is not active");
        }
        {
          SqliteStatement turn_stmt = PrepareOn(
              db,
              "UPDATE managed_session_turns SET state = 'failed', "
              "stop_reason = 'error', error_code = ?, error_message = ?, "
              "completed_at_ms = ? WHERE session_id = ? AND turn_id = ? "
              "AND state = 'running';",
              &ec);
          if (!turn_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          turn_stmt.BindText(1, error_code);
          turn_stmt.BindText(2, error_message);
          turn_stmt.BindInt64(3, now_ms);
          turn_stmt.BindText(4, session_id);
          turn_stmt.BindText(5, turn_id);
          if (!CheckStep(turn_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
        }
        {
          SqliteStatement session_stmt = PrepareOn(
              db,
              "UPDATE managed_sessions SET state = 'idle', "
              "active_turn_id = '', updated_at_ms = ? "
              "WHERE session_id = ? AND active_turn_id = ?;",
              &ec);
          if (!session_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          session_stmt.BindInt64(1, now_ms);
          session_stmt.BindText(2, session_id);
          session_stmt.BindText(3, turn_id);
          if (!CheckStep(session_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        ManagedSessionRecord record;
        if (!LoadManagedSessionById(db, session_id, &record, &found, &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        if (!found) {
          return common::Result<ManagedSessionRecord>::Failure(
              "session_not_found", "session not found");
        }
        return common::Result<ManagedSessionRecord>::Success(
            std::move(record));
      },
      std::move(complete));
}

void Store::UpsertSessionItemAsync(
    std::string machine_id, protocol::SessionItemUpsert upsert,
    ResultCompletion<protocol::SessionItemAck> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<protocol::SessionItemAck>(
      [machine_id = std::move(machine_id), upsert = std::move(upsert),
       now_ms](sqlite3* db) mutable {
        const std::string payload_json =
            protocol::SerializeJson(upsert.item.payload);
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<protocol::SessionItemAck>::Failure(
              ec.message());
        }
        ManagedSessionRecord session;
        bool found = false;
        if (!LoadManagedSessionById(db, upsert.session_id, &session, &found,
                                    &ec)) {
          return RollbackDbFailure<protocol::SessionItemAck>(db,
                                                              ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<protocol::SessionItemAck>(
              db, "session_not_found", "managed session not found");
        }
        if (session.machine_id != machine_id) {
          return RollbackBusinessFailure<protocol::SessionItemAck>(
              db, "invalid_request", "session belongs to another machine");
        }
        std::uint64_t existing_outbox = 0;
        bool has_existing = false;
        {
          SqliteStatement existing_stmt = PrepareOn(
              db,
              "SELECT item_seq, outbox_seq FROM session_items "
              "WHERE session_id = ? AND item_id = ?;",
              &ec);
          if (!existing_stmt) {
            return RollbackDbFailure<protocol::SessionItemAck>(db,
                                                                ec.message());
          }
          existing_stmt.BindText(1, upsert.session_id);
          existing_stmt.BindText(2, upsert.item.item_id);
          const int rc = existing_stmt.Step();
          if (rc == SQLITE_ROW) {
            if (existing_stmt.ColumnInt64(0) != upsert.item.item_seq) {
              return RollbackBusinessFailure<protocol::SessionItemAck>(
                  db, "item_seq_conflict", "item_seq changed for item");
            }
            has_existing = true;
            existing_outbox = static_cast<std::uint64_t>(
                std::max<std::int64_t>(0, existing_stmt.ColumnInt64(1)));
          } else if (rc != SQLITE_DONE) {
            return RollbackDbFailure<protocol::SessionItemAck>(
                db, SqlError(rc).message());
          }
        }
        if (!has_existing) {
          SqliteStatement seq_stmt = PrepareOn(
              db,
              "SELECT item_id FROM session_items WHERE session_id = ? "
              "AND item_seq = ?;",
              &ec);
          if (!seq_stmt) {
            return RollbackDbFailure<protocol::SessionItemAck>(db,
                                                                ec.message());
          }
          seq_stmt.BindText(1, upsert.session_id);
          seq_stmt.BindInt64(2, upsert.item.item_seq);
          const int rc = seq_stmt.Step();
          if (rc == SQLITE_ROW) {
            return RollbackBusinessFailure<protocol::SessionItemAck>(
                db, "item_seq_conflict", "item_seq is used by another item");
          }
          if (rc != SQLITE_DONE) {
            return RollbackDbFailure<protocol::SessionItemAck>(
                db, SqlError(rc).message());
          }
          SqliteStatement insert_stmt = PrepareOn(
              db,
              "INSERT INTO session_items (session_id, item_id, item_seq, "
              "turn_id, kind, payload_json, completed, truncated, "
              "outbox_seq, created_at_ms, updated_at_ms) VALUES (?, ?, ?, "
              "?, ?, ?, ?, ?, ?, ?, ?);",
              &ec);
          if (!insert_stmt) {
            return RollbackDbFailure<protocol::SessionItemAck>(db,
                                                                ec.message());
          }
          insert_stmt.BindText(1, upsert.session_id);
          insert_stmt.BindText(2, upsert.item.item_id);
          insert_stmt.BindInt64(3, upsert.item.item_seq);
          insert_stmt.BindText(4, upsert.item.turn_id);
          insert_stmt.BindText(5, upsert.item.kind);
          insert_stmt.BindText(6, payload_json);
          insert_stmt.BindInt64(7, upsert.item.completed ? 1 : 0);
          insert_stmt.BindInt64(8, upsert.item.truncated ? 1 : 0);
          insert_stmt.BindInt64(9, upsert.outbox_seq);
          insert_stmt.BindInt64(10, now_ms);
          insert_stmt.BindInt64(11, now_ms);
          if (!CheckStep(insert_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<protocol::SessionItemAck>(db,
                                                                ec.message());
          }
        } else if (static_cast<std::uint64_t>(upsert.outbox_seq) >=
                   existing_outbox) {
          SqliteStatement update_stmt = PrepareOn(
              db,
              "UPDATE session_items SET turn_id = ?, kind = ?, "
              "payload_json = ?, completed = ?, truncated = ?, "
              "outbox_seq = ?, updated_at_ms = ? WHERE session_id = ? "
              "AND item_id = ?;",
              &ec);
          if (!update_stmt) {
            return RollbackDbFailure<protocol::SessionItemAck>(db,
                                                                ec.message());
          }
          update_stmt.BindText(1, upsert.item.turn_id);
          update_stmt.BindText(2, upsert.item.kind);
          update_stmt.BindText(3, payload_json);
          update_stmt.BindInt64(4, upsert.item.completed ? 1 : 0);
          update_stmt.BindInt64(5, upsert.item.truncated ? 1 : 0);
          update_stmt.BindInt64(6, upsert.outbox_seq);
          update_stmt.BindInt64(7, now_ms);
          update_stmt.BindText(8, upsert.session_id);
          update_stmt.BindText(9, upsert.item.item_id);
          if (!CheckStep(update_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<protocol::SessionItemAck>(db,
                                                                ec.message());
          }
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<protocol::SessionItemAck>(db,
                                                              ec.message());
        }
        protocol::SessionItemAck ack;
        ack.session_id = upsert.session_id;
        const std::uint64_t incoming = static_cast<std::uint64_t>(
            std::max<std::int64_t>(0, upsert.outbox_seq));
        const std::uint64_t acked =
            std::max<std::uint64_t>(incoming, existing_outbox);
        ack.acked_outbox_seq =
            acked > static_cast<std::uint64_t>(
                        std::numeric_limits<std::int64_t>::max())
                ? std::numeric_limits<std::int64_t>::max()
                : static_cast<std::int64_t>(acked);
        return common::Result<protocol::SessionItemAck>::Success(
            std::move(ack));
      },
      std::move(complete));
}

void Store::CompleteManagedTurnAsync(
    std::string machine_id, protocol::SessionTurnCompleted completed,
    ResultCompletion<ManagedSessionRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<ManagedSessionRecord>(
      [machine_id = std::move(machine_id), completed = std::move(completed),
       now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        ManagedSessionRecord session;
        bool found = false;
        if (!LoadManagedSessionById(db, completed.session_id, &session,
                                    &found, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<ManagedSessionRecord>(
              db, "session_not_found", "managed session not found");
        }
        if (session.machine_id != machine_id) {
          return RollbackBusinessFailure<ManagedSessionRecord>(
              db, "invalid_request", "session belongs to another machine");
        }
        std::string turn_state;
        std::string turn_stop_reason;
        {
          SqliteStatement turn_stmt = PrepareOn(
              db,
              "SELECT state, stop_reason FROM managed_session_turns "
              "WHERE session_id = ? AND turn_id = ?;",
              &ec);
          if (!turn_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          turn_stmt.BindText(1, completed.session_id);
          turn_stmt.BindText(2, completed.turn_id);
          const int rc = turn_stmt.Step();
          if (rc == SQLITE_DONE) {
            return RollbackBusinessFailure<ManagedSessionRecord>(
                db, "invalid_state", "unknown turn");
          }
          if (rc != SQLITE_ROW) {
            return RollbackDbFailure<ManagedSessionRecord>(
                db, SqlError(rc).message());
          }
          turn_state = turn_stmt.ColumnText(0);
          turn_stop_reason = turn_stmt.ColumnText(1);
        }
        if (turn_state == "completed") {
          if (turn_stop_reason != completed.stop_reason) {
            return RollbackBusinessFailure<ManagedSessionRecord>(
                db, "invalid_state", "turn already completed");
          }
          if (!CommitTransaction(db, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          ManagedSessionRecord record;
          if (!LoadManagedSessionById(db, completed.session_id, &record,
                                      &found, &ec)) {
            return common::Result<ManagedSessionRecord>::Failure(ec.message());
          }
          if (!found) {
            return common::Result<ManagedSessionRecord>::Failure(
                "session_not_found", "session not found");
          }
          return common::Result<ManagedSessionRecord>::Success(
              std::move(record));
        }
        if (session.active_turn_id != completed.turn_id) {
          return RollbackBusinessFailure<ManagedSessionRecord>(
              db, "invalid_state", "turn is not active");
        }
        {
          SqliteStatement turn_stmt = PrepareOn(
              db,
              "UPDATE managed_session_turns SET state = 'completed', "
              "stop_reason = ?, error_code = ?, error_message = ?, "
              "completed_at_ms = ? WHERE session_id = ? AND turn_id = ? "
              "AND state = 'running';",
              &ec);
          if (!turn_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          turn_stmt.BindText(1, completed.stop_reason);
          turn_stmt.BindText(2, completed.error_code);
          turn_stmt.BindText(3, completed.error_message);
          turn_stmt.BindInt64(4, now_ms);
          turn_stmt.BindText(5, completed.session_id);
          turn_stmt.BindText(6, completed.turn_id);
          if (!CheckStep(turn_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          if (sqlite3_changes(db) != 1) {
            return RollbackBusinessFailure<ManagedSessionRecord>(
                db, "invalid_state", "turn state changed");
          }
        }
        std::string next_state = "idle";
        std::string next_error_code;
        std::string next_error_message;
        if (completed.stop_reason == "runtime_lost") {
          next_state = "lost";
          next_error_code = completed.error_code.empty()
                                 ? "runtime_lost"
                                 : completed.error_code;
          next_error_message = completed.error_message.empty()
                                   ? "runtime lost during turn"
                                   : completed.error_message;
        } else if (session.state == "closed") {
          next_state = "closed";
        }
        {
          SqliteStatement session_stmt = PrepareOn(
              db,
              "UPDATE managed_sessions SET state = ?, active_turn_id = '', "
              "updated_at_ms = ?, error_code = ?, error_message = ? "
              "WHERE session_id = ?;",
              &ec);
          if (!session_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          session_stmt.BindText(1, next_state);
          session_stmt.BindInt64(2, now_ms);
          session_stmt.BindText(3, next_error_code);
          session_stmt.BindText(4, next_error_message);
          session_stmt.BindText(5, completed.session_id);
          if (!CheckStep(session_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
        }
        std::string task_state = "done";
        if (completed.stop_reason == "cancelled") {
          task_state = "cancelled";
        } else if (completed.stop_reason == "error" ||
                   completed.stop_reason == "runtime_lost") {
          task_state = "failed";
        }
        if (!UpdateManagedTaskStateForSessionOnDb(
                db, completed.session_id, "", task_state, now_ms, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        if (!ExpirePendingSessionGatesOnDb(db, completed.session_id, now_ms,
                                           &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        ManagedSessionRecord record;
        if (!LoadManagedSessionById(db, completed.session_id, &record,
                                    &found, &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        if (!found) {
          return common::Result<ManagedSessionRecord>::Failure(
              "session_not_found", "session not found");
        }
        return common::Result<ManagedSessionRecord>::Success(
            std::move(record));
      },
      std::move(complete));
}

void Store::MarkManagedSessionLostAsync(
    std::string machine_id, protocol::SessionLost lost,
    ResultCompletion<ManagedSessionRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<ManagedSessionRecord>(
      [machine_id = std::move(machine_id), lost = std::move(lost),
       now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        ManagedSessionRecord session;
        bool found = false;
        if (!LoadManagedSessionById(db, lost.session_id, &session, &found,
                                    &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<ManagedSessionRecord>(
              db, "session_not_found", "managed session not found");
        }
        if (session.machine_id != machine_id) {
          return RollbackBusinessFailure<ManagedSessionRecord>(
              db, "invalid_request", "session belongs to another machine");
        }
        if (session.state == "lost" || session.state == "closed" ||
            session.state == "failed") {
          if (!CommitTransaction(db, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          ManagedSessionRecord record;
          if (!LoadManagedSessionById(db, lost.session_id, &record, &found,
                                      &ec)) {
            return common::Result<ManagedSessionRecord>::Failure(
                ec.message());
          }
          if (!found) {
            return common::Result<ManagedSessionRecord>::Failure(
                "session_not_found", "session not found");
          }
          return common::Result<ManagedSessionRecord>::Success(
              std::move(record));
        }
        std::string message = lost.message;
        if (message.empty()) {
          message = lost.reason.empty() ? "runtime exited" : lost.reason;
        }
        if (!CompleteActiveTurnRuntimeLostOnDb(db, session, "runtime_lost",
                                               message, now_ms, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        if (!UpdateManagedTaskStateForSessionOnDb(
                db, lost.session_id, "", "failed", now_ms, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        ManagedSessionRecord record;
        if (!LoadManagedSessionById(db, lost.session_id, &record, &found,
                                    &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        if (!found) {
          return common::Result<ManagedSessionRecord>::Failure(
              "session_not_found", "session not found");
        }
        return common::Result<ManagedSessionRecord>::Success(
            std::move(record));
      },
      std::move(complete));
}

void Store::MarkConnectionManagedSessionsLostAsync(
    std::string machine_id, std::string connection_id,
    ResultCompletion<std::vector<std::string>> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<std::vector<std::string>>(
      [machine_id = std::move(machine_id),
       connection_id = std::move(connection_id),
       now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<std::vector<std::string>>::Failure(
              ec.message());
        }
        std::vector<std::string> session_ids;
        {
          SqliteStatement ids_stmt = PrepareOn(
              db,
              "SELECT session_id FROM managed_sessions WHERE machine_id = ? "
              "AND connection_id = ? AND state IN ('provisioning', 'idle', "
              "'running', 'waiting_gate') ORDER BY session_id;",
              &ec);
          if (!ids_stmt) {
            return RollbackDbFailure<std::vector<std::string>>(
                db, ec.message());
          }
          ids_stmt.BindText(1, machine_id);
          ids_stmt.BindText(2, connection_id);
          int rc = SQLITE_OK;
          while ((rc = ids_stmt.Step()) == SQLITE_ROW) {
            session_ids.push_back(ids_stmt.ColumnText(0));
          }
          if (rc != SQLITE_DONE) {
            return RollbackDbFailure<std::vector<std::string>>(
                db, SqlError(rc).message());
          }
        }
        for (const std::string& session_id : session_ids) {
          ManagedSessionRecord session;
          bool found = false;
          if (!LoadManagedSessionById(db, session_id, &session, &found,
                                      &ec)) {
            return RollbackDbFailure<std::vector<std::string>>(
                db, ec.message());
          }
          if (!found) {
            continue;
          }
          if (!CompleteActiveTurnRuntimeLostOnDb(
                  db, session, "runtime_lost", "worker connection closed",
                  now_ms, &ec)) {
            return RollbackDbFailure<std::vector<std::string>>(
                db, ec.message());
          }
          if (!UpdateManagedTaskStateForSessionOnDb(
                  db, session_id, "", "failed", now_ms, &ec)) {
            return RollbackDbFailure<std::vector<std::string>>(
                db, ec.message());
          }
          if (session.workspace.state == "provisioning") {
            SqliteStatement ws_stmt = PrepareOn(
                db,
                "UPDATE workspaces SET state = 'failed', updated_at_ms = ? "
                "WHERE id = ? AND state = 'provisioning';",
                &ec);
            if (!ws_stmt) {
              return RollbackDbFailure<std::vector<std::string>>(
                  db, ec.message());
            }
            ws_stmt.BindInt64(1, now_ms);
            ws_stmt.BindInt64(2, session.workspace_id);
            if (!CheckStep(ws_stmt.Step(), SQLITE_DONE, &ec)) {
              return RollbackDbFailure<std::vector<std::string>>(
                  db, ec.message());
            }
          }
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<std::vector<std::string>>(db,
                                                              ec.message());
        }
        return common::Result<std::vector<std::string>>::Success(
            std::move(session_ids));
      },
      std::move(complete));
}

void Store::CloseManagedSessionAsync(
    std::string session_id,
    ResultCompletion<ManagedSessionRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<ManagedSessionRecord>(
      [session_id = std::move(session_id), now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        ManagedSessionRecord session;
        bool found = false;
        if (!LoadManagedSessionById(db, session_id, &session, &found, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<ManagedSessionRecord>(
              db, "session_not_found", "managed session not found");
        }
        if (session.state == "closed") {
          if (!CommitTransaction(db, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          ManagedSessionRecord record;
          if (!LoadManagedSessionById(db, session_id, &record, &found, &ec)) {
            return common::Result<ManagedSessionRecord>::Failure(
                ec.message());
          }
          if (!found) {
            return common::Result<ManagedSessionRecord>::Failure(
                "session_not_found", "session not found");
          }
          return common::Result<ManagedSessionRecord>::Success(
              std::move(record));
        }
        if (!session.active_turn_id.empty()) {
          SqliteStatement turn_stmt = PrepareOn(
              db,
              "UPDATE managed_session_turns SET state = 'completed', "
              "stop_reason = 'cancelled', completed_at_ms = ? "
              "WHERE session_id = ? AND turn_id = ? AND state = 'running';",
              &ec);
          if (!turn_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          turn_stmt.BindInt64(1, now_ms);
          turn_stmt.BindText(2, session_id);
          turn_stmt.BindText(3, session.active_turn_id);
          if (!CheckStep(turn_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
        }
        if (!ExpirePendingSessionGatesOnDb(db, session_id, now_ms, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        {
          SqliteStatement session_stmt = PrepareOn(
              db,
              "UPDATE managed_sessions SET state = 'closed', "
              "active_turn_id = '', closed_at_ms = ?, updated_at_ms = ?, "
              "error_code = '', error_message = '' WHERE session_id = ?;",
              &ec);
          if (!session_stmt) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
          session_stmt.BindInt64(1, now_ms);
          session_stmt.BindInt64(2, now_ms);
          session_stmt.BindText(3, session_id);
          if (!CheckStep(session_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
          }
        }
        if (!UpdateManagedTaskStateForSessionOnDb(
                db, session_id, "", "cancelled", now_ms, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<ManagedSessionRecord>(db, ec.message());
        }
        ManagedSessionRecord record;
        if (!LoadManagedSessionById(db, session_id, &record, &found, &ec)) {
          return common::Result<ManagedSessionRecord>::Failure(ec.message());
        }
        if (!found) {
          return common::Result<ManagedSessionRecord>::Failure(
              "session_not_found", "session not found");
        }
        return common::Result<ManagedSessionRecord>::Success(
            std::move(record));
      },
      std::move(complete));
}

void Store::ListSessionItemsAsync(
    std::string session_id, std::int64_t after_seq, int limit,
    ResultCompletion<SessionItemPage> complete) {
  SubmitDb<SessionItemPage>(
      [session_id = std::move(session_id), after_seq,
       limit](sqlite3* db) mutable {
        if (after_seq < 0) {
          return common::Result<SessionItemPage>::Failure(
              "invalid_request", "after_seq must be >= 0");
        }
        const int clamped_limit = std::clamp(limit, 1, 200);
        ErrorCode ec;
        {
          SqliteStatement exists_stmt = PrepareOn(
              db, "SELECT 1 FROM managed_sessions WHERE session_id = ?;",
              &ec);
          if (!exists_stmt) {
            return common::Result<SessionItemPage>::Failure(ec.message());
          }
          exists_stmt.BindText(1, session_id);
          const int rc = exists_stmt.Step();
          if (rc == SQLITE_DONE) {
            return common::Result<SessionItemPage>::Failure(
                "session_not_found", "managed session not found");
          }
          if (rc != SQLITE_ROW) {
            return common::Result<SessionItemPage>::Failure(
                SqlError(rc).message());
          }
        }
        SqliteStatement stmt = PrepareOn(
            db,
            "SELECT session_id, item_id, item_seq, turn_id, kind, "
            "payload_json, completed, truncated, outbox_seq, "
            "created_at_ms, updated_at_ms FROM session_items "
            "WHERE session_id = ? AND item_seq > ? ORDER BY item_seq ASC "
            "LIMIT ?;",
            &ec);
        if (!stmt) {
          return common::Result<SessionItemPage>::Failure(ec.message());
        }
        stmt.BindText(1, session_id);
        stmt.BindInt64(2, after_seq);
        stmt.BindInt64(3, clamped_limit + 1);
        SessionItemPage page;
        int rc = SQLITE_OK;
        while ((rc = stmt.Step()) == SQLITE_ROW) {
          SessionItemRecord item;
          item.session_id = stmt.ColumnText(0);
          item.item_id = stmt.ColumnText(1);
          item.item_seq = stmt.ColumnInt64(2);
          item.turn_id = stmt.ColumnText(3);
          item.kind = stmt.ColumnText(4);
          item.payload = ParseStoredJson(stmt.ColumnText(5));
          item.completed = stmt.ColumnInt64(6) != 0;
          item.truncated = stmt.ColumnInt64(7) != 0;
          item.outbox_seq = stmt.ColumnInt64(8);
          item.created_at_ms = stmt.ColumnInt64(9);
          item.updated_at_ms = stmt.ColumnInt64(10);
          page.items.push_back(std::move(item));
        }
        if (rc != SQLITE_DONE) {
          return common::Result<SessionItemPage>::Failure(
              SqlError(rc).message());
        }
        if (static_cast<int>(page.items.size()) > clamped_limit) {
          page.items.pop_back();
          page.has_more = true;
        }
        page.next_cursor =
            page.items.empty() ? after_seq : page.items.back().item_seq;
        return common::Result<SessionItemPage>::Success(std::move(page));
      },
      std::move(complete));
}
void Store::CheckWorkspaceRemovableAsync(
    std::int64_t workspace_id,
    ResultCompletion<WorkspaceRecord> complete) {
  SubmitDb<WorkspaceRecord>(
      [workspace_id](sqlite3* db) {
        ErrorCode ec;
        WorkspaceRecord workspace;
        bool found = false;
        if (!LoadWorkspaceById(db, workspace_id, &workspace, &found, &ec)) {
          return common::Result<WorkspaceRecord>::Failure(ec.message());
        }
        if (!found) {
          return common::Result<WorkspaceRecord>::Failure(
              "workspace_not_found", "workspace not found");
        }
        if (workspace.state != "ready") {
          return common::Result<WorkspaceRecord>::Failure(
              "workspace_not_ready",
              "workspace is " + workspace.state);
        }
        bool active = false;
        if (!HasActiveSessionForWorkspace(db, workspace_id, &active, &ec)) {
          return common::Result<WorkspaceRecord>::Failure(ec.message());
        }
        if (active) {
          return common::Result<WorkspaceRecord>::Failure(
              "workspace_busy",
              "workspace has an active managed session");
        }
        return common::Result<WorkspaceRecord>::Success(
            std::move(workspace));
      },
      std::move(complete));
}

void Store::MarkWorkspaceRemovedAsync(
    std::int64_t workspace_id,
    ResultCompletion<WorkspaceRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<WorkspaceRecord>(
      [workspace_id, now_ms](sqlite3* db) {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<WorkspaceRecord>::Failure(ec.message());
        }
        WorkspaceRecord workspace;
        bool found = false;
        if (!LoadWorkspaceById(db, workspace_id, &workspace, &found, &ec)) {
          return RollbackDbFailure<WorkspaceRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<WorkspaceRecord>(
              db, "workspace_not_found", "workspace not found");
        }
        if (workspace.state != "ready") {
          return RollbackBusinessFailure<WorkspaceRecord>(
              db, "workspace_not_ready",
              "workspace is " + workspace.state);
        }
        bool active = false;
        if (!HasActiveSessionForWorkspace(db, workspace_id, &active, &ec)) {
          return RollbackDbFailure<WorkspaceRecord>(db, ec.message());
        }
        if (active) {
          return RollbackBusinessFailure<WorkspaceRecord>(
              db, "workspace_busy",
              "workspace has an active managed session");
        }
        {
          SqliteStatement stmt = PrepareOn(
              db,
              "UPDATE workspaces SET state = 'removed', updated_at_ms = ? "
              "WHERE id = ?;",
              &ec);
          if (!stmt) {
            return RollbackDbFailure<WorkspaceRecord>(db, ec.message());
          }
          stmt.BindInt64(1, now_ms);
          stmt.BindInt64(2, workspace_id);
          if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<WorkspaceRecord>(db, ec.message());
          }
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<WorkspaceRecord>(db, ec.message());
        }
        workspace.state = "removed";
        workspace.updated_at_ms = now_ms;
        return common::Result<WorkspaceRecord>::Success(
            std::move(workspace));
      },
      std::move(complete));
}

void Store::RequestSessionPermissionAsync(
    std::string machine_id, protocol::PermissionRequest request,
    ResultCompletion<GatePendingResult> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<GatePendingResult>(
      [machine_id = std::move(machine_id), request = std::move(request),
       now_ms](sqlite3* db) mutable {
        if (request.risk_reason.empty()) {
          return common::Result<GatePendingResult>::Failure(
              "invalid_request", "risk_reason must not be empty");
        }
        boost::json::object operation;
        operation["permission_id"] = request.permission_id;
        operation["tool_call"] = request.tool_call;
        operation["options"] = request.options;
        const std::string operation_json =
            protocol::SerializeJson(operation);
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<GatePendingResult>::Failure(ec.message());
        }
        ManagedSessionRecord session;
        bool found = false;
        if (!LoadManagedSessionById(db, request.session_id, &session, &found,
                                    &ec)) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<GatePendingResult>(
              db, "session_not_found", "managed session not found");
        }
        if (session.machine_id != machine_id) {
          return RollbackBusinessFailure<GatePendingResult>(
              db, "invalid_request", "session belongs to another machine");
        }
        const protocol::SessionCapabilities capabilities =
            protocol::EffectiveSessionCapabilities(session.adapter,
                                                   session.capabilities);
        if (!capabilities.permission_gates) {
          return RollbackBusinessFailure<GatePendingResult>(
              db, std::string(protocol::kCapabilityNotSupported),
              "session adapter does not support permission gates");
        }
        if ((session.state != "running" && session.state != "waiting_gate") ||
            session.active_turn_id.empty()) {
          return RollbackBusinessFailure<GatePendingResult>(
              db, "invalid_state", "session has no active turn");
        }
        {
          SqliteStatement insert_stmt = PrepareOn(
              db,
              "INSERT INTO gates (task_id, machine_id, session_id, "
              "operation_json, risk_reason, state, created_at_ms) "
              "VALUES (0, ?, ?, ?, ?, 'pending', ?);",
              &ec);
          if (!insert_stmt) {
            return RollbackDbFailure<GatePendingResult>(db, ec.message());
          }
          insert_stmt.BindText(1, machine_id);
          insert_stmt.BindText(2, request.session_id);
          insert_stmt.BindText(3, operation_json);
          insert_stmt.BindText(4, request.risk_reason);
          insert_stmt.BindInt64(5, now_ms);
          if (!CheckStep(insert_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<GatePendingResult>(db, ec.message());
          }
        }
        const std::int64_t gate_id = sqlite3_last_insert_rowid(db);
        {
          SqliteStatement session_stmt = PrepareOn(
              db,
              "UPDATE managed_sessions SET state = 'waiting_gate', "
              "updated_at_ms = ? WHERE session_id = ? AND state IN "
              "('running', 'waiting_gate');",
              &ec);
          if (!session_stmt) {
            return RollbackDbFailure<GatePendingResult>(db, ec.message());
          }
          session_stmt.BindInt64(1, now_ms);
          session_stmt.BindText(2, request.session_id);
          if (!CheckStep(session_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<GatePendingResult>(db, ec.message());
          }
          if (sqlite3_changes(db) != 1) {
            return RollbackBusinessFailure<GatePendingResult>(
                db, "invalid_state", "session state changed");
          }
        }
        if (!UpdateManagedTaskStateForSessionOnDb(
                db, request.session_id, "running", "waiting_gate", now_ms,
                &ec)) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        GatePendingResult result;
        if (!LoadGateById(db, gate_id, &result.gate, &found, &ec)) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<GatePendingResult>(
              db, "inserted gate not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<GatePendingResult>(db, ec.message());
        }
        return common::Result<GatePendingResult>::Success(
            std::move(result));
      },
      std::move(complete));
}

void Store::EvaluateAlertsAsync(
    std::int64_t now_ms,
    ResultCompletion<std::vector<AlertRecord>> complete) {
  SubmitDb<std::vector<AlertRecord>>(
      [this, now_ms](sqlite3* db)
          -> common::Result<std::vector<AlertRecord>> {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<std::vector<AlertRecord>>::Failure(
              ec.message());
        }
        auto fail = [&](ErrorCode error) {
          RollbackTransaction(db);
          return common::Result<std::vector<AlertRecord>>::Failure(
              error.message());
        };
        ec = ExecOn(db,
                    "UPDATE sessions SET state = 'ended' "
                    "WHERE state = 'active' AND EXISTS ("
                    "SELECT 1 FROM tasks t WHERE "
                    "t.owner_machine = sessions.machine_id AND "
                    "t.owner_session = sessions.session_id AND "
                    "t.owner_session != '') AND NOT EXISTS ("
                    "SELECT 1 FROM tasks t WHERE "
                    "t.owner_machine = sessions.machine_id AND "
                    "t.owner_session = sessions.session_id AND "
                    "t.state NOT IN ('done', 'failed', 'cancelled'));");
        if (ec) {
          return fail(ec);
        }

        // Heartbeat-lost alerts.
        std::vector<std::pair<std::string, std::int64_t>> lost_machines;
        {
          SqliteStatement stmt = PrepareOn(
              db,
              "SELECT machine_id, last_seen_ms FROM machines "
              "WHERE revoked = 0 AND first_seen_ms > 0 AND "
              "last_seen_ms > 0;",
              &ec);
          if (!stmt) {
            return fail(ec);
          }
          int rc = SQLITE_OK;
          while ((rc = stmt.Step()) == SQLITE_ROW) {
            const std::string machine_id = stmt.ColumnText(0);
            const std::int64_t last_seen_ms = stmt.ColumnInt64(1);
            if (now_ms > last_seen_ms &&
                now_ms - last_seen_ms >
                    alert_config_.heartbeat_lost_ms) {
              lost_machines.emplace_back(machine_id, last_seen_ms);
            }
          }
          if (rc != SQLITE_DONE) {
            return fail(SqlError(rc));
          }
        }
        std::set<std::string> lost_machine_ids;
        for (const auto& [machine_id, last_seen_ms] : lost_machines) {
          lost_machine_ids.insert(machine_id);
          AlertTrigger trigger;
          trigger.type = "heartbeat_lost";
          trigger.dedupe_key = "machine:" + machine_id;
          trigger.machine_id = machine_id;
          trigger.message = "machine heartbeat is overdue";
          trigger.increment_existing = false;
          boost::json::object details;
          details["last_seen_ms"] = last_seen_ms;
          details["threshold_ms"] = alert_config_.heartbeat_lost_ms;
          trigger.details = std::move(details);
          if (!TriggerAlert(db, trigger, now_ms, &ec)) {
            return fail(ec);
          }
        }
        {
          std::vector<std::int64_t> resolve_ids;
          {
            SqliteStatement stmt = PrepareOn(
                db,
                "SELECT id, machine_id FROM alerts "
                "WHERE type = 'heartbeat_lost' AND state = 'active';",
                &ec);
            if (!stmt) {
              return fail(ec);
            }
            int rc = SQLITE_OK;
            while ((rc = stmt.Step()) == SQLITE_ROW) {
              if (lost_machine_ids.find(stmt.ColumnText(1)) ==
                  lost_machine_ids.end()) {
                resolve_ids.push_back(stmt.ColumnInt64(0));
              }
            }
            if (rc != SQLITE_DONE) {
              return fail(SqlError(rc));
            }
          }
          for (const std::int64_t alert_id : resolve_ids) {
            if (!ResolveAlertById(db, alert_id, now_ms, &ec)) {
              return fail(ec);
            }
          }
        }

        // Stuck-session alerts.
        struct StuckSession {
          std::string machine_id;
          std::string session_id;
          std::int64_t last_event_ms = 0;
        };
        std::vector<StuckSession> stuck_sessions;
        {
          SqliteStatement stmt = PrepareOn(
              db,
              "SELECT machine_id, session_id, last_event_ms FROM sessions "
              "WHERE state = 'active' AND last_event_ms IS NOT NULL;",
              &ec);
          if (!stmt) {
            return fail(ec);
          }
          int rc = SQLITE_OK;
          while ((rc = stmt.Step()) == SQLITE_ROW) {
            const std::int64_t last_event_ms = stmt.ColumnInt64(2);
            if (now_ms > last_event_ms &&
                now_ms - last_event_ms > alert_config_.session_stuck_ms) {
              StuckSession stuck;
              stuck.machine_id = stmt.ColumnText(0);
              stuck.session_id = stmt.ColumnText(1);
              stuck.last_event_ms = last_event_ms;
              stuck_sessions.push_back(std::move(stuck));
            }
          }
          if (rc != SQLITE_DONE) {
            return fail(SqlError(rc));
          }
        }
        std::set<std::string> stuck_keys;
        for (const StuckSession& stuck : stuck_sessions) {
          const std::string key =
              SessionAlertKey(stuck.machine_id, stuck.session_id);
          stuck_keys.insert(key);
          TaskRecord task;
          bool task_found = false;
          if (!LoadLatestTaskForSession(db, stuck.machine_id,
                                        stuck.session_id, &task,
                                        &task_found, &ec)) {
            return fail(ec);
          }
          AlertTrigger trigger;
          trigger.type = "session_stuck";
          trigger.dedupe_key = key;
          trigger.machine_id = stuck.machine_id;
          trigger.session_id = stuck.session_id;
          trigger.task_id = task_found ? task.id : 0;
          trigger.branch = task_found ? task.branch : std::string();
          trigger.message =
              "active session has not emitted an event within threshold";
          trigger.increment_existing = false;
          boost::json::object details;
          details["last_event_ms"] = stuck.last_event_ms;
          details["threshold_ms"] = alert_config_.session_stuck_ms;
          trigger.details = std::move(details);
          if (!TriggerAlert(db, trigger, now_ms, &ec)) {
            return fail(ec);
          }
        }
        {
          std::vector<std::int64_t> resolve_ids;
          {
            SqliteStatement stmt = PrepareOn(
                db,
                "SELECT id, machine_id, session_id FROM alerts "
                "WHERE type = 'session_stuck' AND state = 'active';",
                &ec);
            if (!stmt) {
              return fail(ec);
            }
            int rc = SQLITE_OK;
            while ((rc = stmt.Step()) == SQLITE_ROW) {
              const std::string key =
                  SessionAlertKey(stmt.ColumnText(1), stmt.ColumnText(2));
              if (stuck_keys.find(key) == stuck_keys.end()) {
                resolve_ids.push_back(stmt.ColumnInt64(0));
              }
            }
            if (rc != SQLITE_DONE) {
              return fail(SqlError(rc));
            }
          }
          for (const std::int64_t alert_id : resolve_ids) {
            if (!ResolveAlertById(db, alert_id, now_ms, &ec)) {
              return fail(ec);
            }
          }
        }

        // Lease-conflict alerts resolve once the conflicting lease ends.
        std::vector<std::pair<std::int64_t, std::int64_t>> lease_alerts;
        {
          SqliteStatement stmt = PrepareOn(
              db,
              "SELECT id, details_json FROM alerts "
              "WHERE type = 'lease_conflict' AND state = 'active';",
              &ec);
          if (!stmt) {
            return fail(ec);
          }
          int rc = SQLITE_OK;
          while ((rc = stmt.Step()) == SQLITE_ROW) {
            std::int64_t lease_id = 0;
            const boost::json::value details =
                ParseStoredJson(stmt.ColumnText(1));
            if (details.is_object()) {
              const boost::json::value* value =
                  details.as_object().if_contains("conflicting_lease_id");
              if (value != nullptr && value->is_int64()) {
                lease_id = value->get_int64();
              }
            }
            lease_alerts.emplace_back(stmt.ColumnInt64(0), lease_id);
          }
          if (rc != SQLITE_DONE) {
            return fail(SqlError(rc));
          }
        }
        for (const auto& [alert_id, lease_id] : lease_alerts) {
          bool active = false;
          if (lease_id > 0) {
            LeaseRecord lease;
            bool found = false;
            if (!LoadLeaseById(db, lease_id, &lease, &found, &ec)) {
              return fail(ec);
            }
            active = found && lease.state == "active" &&
                     lease.expires_at_ms > now_ms;
          }
          if (!active && !ResolveAlertById(db, alert_id, now_ms, &ec)) {
            return fail(ec);
          }
        }

        // Token-budget alerts clear when the session ends.
        {
          SqliteStatement stmt = PrepareOn(
              db,
              "UPDATE alerts SET state = 'resolved', resolved_at_ms = ?, "
              "notified = 0 WHERE type = 'token_budget_exceeded' AND "
              "state = 'active' AND NOT EXISTS (SELECT 1 FROM sessions s "
              "WHERE s.machine_id = alerts.machine_id AND "
              "s.session_id = alerts.session_id AND s.state = 'active');",
              &ec);
          if (!stmt) {
            return fail(ec);
          }
          stmt.BindInt64(1, now_ms);
          if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
            return fail(ec);
          }
        }

        // Branch-drift alerts tied to a finished task clear on completion.
        {
          SqliteStatement stmt = PrepareOn(
              db,
              "UPDATE alerts SET state = 'resolved', resolved_at_ms = ?, "
              "notified = 0 WHERE type = 'branch_drift' AND "
              "state = 'active' AND task_id > 0 AND "
              "dedupe_key LIKE 'task:%' AND EXISTS ("
              "SELECT 1 FROM tasks t WHERE t.id = alerts.task_id AND "
              "t.state IN ('done', 'failed', 'cancelled'));",
              &ec);
          if (!stmt) {
            return fail(ec);
          }
          stmt.BindInt64(1, now_ms);
          if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
            return fail(ec);
          }
        }

        std::vector<AlertRecord> changed;
        {
          SqliteStatement stmt = PrepareOn(
              db, AlertSelectSql(
                      "FROM alerts WHERE notified = 0 ORDER BY id ASC;"),
              &ec);
          if (!stmt) {
            return fail(ec);
          }
          int rc = SQLITE_OK;
          while ((rc = stmt.Step()) == SQLITE_ROW) {
            changed.push_back(ReadAlertRow(stmt));
          }
          if (rc != SQLITE_DONE) {
            return fail(SqlError(rc));
          }
        }
        {
          SqliteStatement stmt = PrepareOn(
              db,
              "UPDATE alerts SET notified = 1 WHERE notified = 0;",
              &ec);
          if (!stmt) {
            return fail(ec);
          }
          if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
            return fail(ec);
          }
        }
        if (!CommitTransaction(db, &ec)) {
          RollbackTransaction(db);
          return common::Result<std::vector<AlertRecord>>::Failure(
              ec.message());
        }
        return common::Result<std::vector<AlertRecord>>::Success(
            std::move(changed));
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

void Store::SendAgentMessageAsync(
    std::string machine_id, protocol::AgentMessageSendRequest request,
    ResultCompletion<protocol::AgentMessage> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<protocol::AgentMessage>(
      [machine_id = std::move(machine_id), request = std::move(request),
       now_ms](sqlite3* db) mutable
          -> common::Result<protocol::AgentMessage> {
        return InsertAgentMessage(
            db, machine_id, request.session_id, request.target_machine_id,
            request.target_session_id, request.body, true, now_ms);
      },
      std::move(complete));
}

void Store::SendOperatorMessageAsync(
    std::string target_machine_id, std::string target_session_id,
    std::string body, ResultCompletion<protocol::AgentMessage> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<protocol::AgentMessage>(
      [target_machine_id = std::move(target_machine_id),
       target_session_id = std::move(target_session_id),
       body = std::move(body), now_ms](sqlite3* db) mutable
          -> common::Result<protocol::AgentMessage> {
        return InsertAgentMessage(
            db, protocol::kHubOperatorMachineId,
            protocol::kHubOperatorSessionId, target_machine_id,
            target_session_id, body, false, now_ms);
      },
      std::move(complete));
}

void Store::PendingAgentMessagesForMachineAsync(
    std::string machine_id,
    ResultCompletion<std::vector<protocol::AgentMessage>> complete) {
  SubmitDb<std::vector<protocol::AgentMessage>>(
      [machine_id = std::move(machine_id)](sqlite3* db) mutable
          -> common::Result<std::vector<protocol::AgentMessage>> {
        ErrorCode ec;
        SqliteStatement stmt = PrepareOn(
            db,
            AgentMessageSelectSql(
                "FROM agent_messages WHERE to_machine_id = ? "
                "AND state = 'queued' ORDER BY id ASC;"),
            &ec);
        if (!stmt) {
          return common::Result<std::vector<protocol::AgentMessage>>::Failure(
              ec.message());
        }
        stmt.BindText(1, machine_id);
        std::vector<protocol::AgentMessage> messages;
        int rc = SQLITE_OK;
        while ((rc = stmt.Step()) == SQLITE_ROW) {
          messages.push_back(ReadAgentMessageRow(stmt));
        }
        if (rc != SQLITE_DONE) {
          return common::Result<std::vector<protocol::AgentMessage>>::Failure(
              SqlError(rc).message());
        }
        return common::Result<std::vector<protocol::AgentMessage>>::Success(
            std::move(messages));
      },
      std::move(complete));
}

void Store::ListAgentInboxAsync(
    std::string machine_id, std::string session_id,
    ResultCompletion<std::vector<protocol::AgentMessage>> complete) {
  SubmitDb<std::vector<protocol::AgentMessage>>(
      [machine_id = std::move(machine_id),
       session_id = std::move(session_id)](sqlite3* db) mutable
          -> common::Result<std::vector<protocol::AgentMessage>> {
        ErrorCode ec;
        SqliteStatement stmt = PrepareOn(
            db,
            AgentMessageSelectSql(
                "FROM agent_messages WHERE to_machine_id = ? "
                "AND to_session_id = ? AND state = 'delivered' "
                "AND consumed_at_ms IS NULL ORDER BY id ASC LIMIT ?;"),
            &ec);
        if (!stmt) {
          return common::Result<std::vector<protocol::AgentMessage>>::Failure(
              ec.message());
        }
        stmt.BindText(1, machine_id);
        stmt.BindText(2, session_id);
        stmt.BindInt64(3, kMaxAgentInboxPage);
        std::vector<protocol::AgentMessage> messages;
        int rc = SQLITE_OK;
        while ((rc = stmt.Step()) == SQLITE_ROW) {
          messages.push_back(ReadAgentMessageRow(stmt));
        }
        if (rc != SQLITE_DONE) {
          return common::Result<std::vector<protocol::AgentMessage>>::Failure(
              SqlError(rc).message());
        }
        return common::Result<std::vector<protocol::AgentMessage>>::Success(
            std::move(messages));
      },
      std::move(complete));
}

void Store::ConsumeAgentMessageAsync(
    std::string machine_id, std::string session_id,
    std::int64_t message_id,
    ResultCompletion<protocol::AgentMessage> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<protocol::AgentMessage>(
      [machine_id = std::move(machine_id),
       session_id = std::move(session_id), message_id,
       now_ms](sqlite3* db) mutable
          -> common::Result<protocol::AgentMessage> {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<protocol::AgentMessage>::Failure(
              ec.message());
        }
        protocol::AgentMessage existing;
        {
          SqliteStatement select_stmt = PrepareOn(
              db, AgentMessageSelectSql("FROM agent_messages WHERE id = ?;"),
              &ec);
          if (!select_stmt) {
            return RollbackDbFailure<protocol::AgentMessage>(db,
                                                             ec.message());
          }
          select_stmt.BindInt64(1, message_id);
          const int rc = select_stmt.Step();
          if (rc == SQLITE_DONE) {
            return RollbackBusinessFailure<protocol::AgentMessage>(
                db, "message_not_found", "agent message not found");
          }
          if (rc != SQLITE_ROW) {
            return RollbackDbFailure<protocol::AgentMessage>(
                db, SqlError(rc).message());
          }
          existing = ReadAgentMessageRow(select_stmt);
        }
        if (existing.to_machine_id != machine_id ||
            existing.to_session_id != session_id) {
          return RollbackBusinessFailure<protocol::AgentMessage>(
              db, "message_not_found", "agent message not found");
        }
        if (existing.state == "consumed") {
          RollbackTransaction(db);
          return common::Result<protocol::AgentMessage>::Success(
              std::move(existing));
        }
        if (existing.state != "delivered") {
          return RollbackBusinessFailure<protocol::AgentMessage>(
              db, "invalid_state", "agent message has not been delivered");
        }
        {
          SqliteStatement update_stmt = PrepareOn(
              db,
              "UPDATE agent_messages SET state = 'consumed', "
              "consumed_at_ms = ? WHERE id = ? AND state = 'delivered';",
              &ec);
          if (!update_stmt) {
            return RollbackDbFailure<protocol::AgentMessage>(db,
                                                             ec.message());
          }
          update_stmt.BindInt64(1, now_ms);
          update_stmt.BindInt64(2, message_id);
          if (!CheckStep(update_stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<protocol::AgentMessage>(db,
                                                             ec.message());
          }
        }
        protocol::AgentMessage consumed;
        {
          SqliteStatement select_stmt = PrepareOn(
              db, AgentMessageSelectSql("FROM agent_messages WHERE id = ?;"),
              &ec);
          if (!select_stmt) {
            return RollbackDbFailure<protocol::AgentMessage>(db,
                                                             ec.message());
          }
          select_stmt.BindInt64(1, message_id);
          const int rc = select_stmt.Step();
          if (rc != SQLITE_ROW) {
            return RollbackDbFailure<protocol::AgentMessage>(
                db, SqlError(rc == SQLITE_DONE ? SQLITE_ERROR : rc).message());
          }
          consumed = ReadAgentMessageRow(select_stmt);
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<protocol::AgentMessage>(db,
                                                           ec.message());
        }
        return common::Result<protocol::AgentMessage>::Success(
            std::move(consumed));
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
            "required_capabilities_json, path_scope_json, execution_mode, "
            "attach_code_hash, state, created_at_ms, updated_at_ms) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, 'pending', ?, ?);",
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
        stmt.BindText(7, task.execution_mode);
        stmt.BindText(8, task.attach_code_hash);
        stmt.BindInt64(9, now_ms);
        stmt.BindInt64(10, now_ms);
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

void Store::GetTaskAsync(std::int64_t task_id,
                         ResultCompletion<TaskRecord> complete) {
  SubmitDb<TaskRecord>(
      [task_id](sqlite3* db) {
        ErrorCode ec;
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, task_id, &task, &found, &ec)) {
          return common::Result<TaskRecord>::Failure(ec.message());
        }
        if (!found) {
          return common::Result<TaskRecord>::Failure("task_not_found",
                                                     "task not found");
        }
        return common::Result<TaskRecord>::Success(std::move(task));
      },
      std::move(complete));
}

void Store::GetTaskDetailAsync(
    std::int64_t task_id, ResultCompletion<TaskDetailRecord> complete) {
  SubmitDb<TaskDetailRecord>(
      [task_id](sqlite3* db) {
        ErrorCode ec;
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, task_id, &task, &found, &ec)) {
          return common::Result<TaskDetailRecord>::Failure(ec.message());
        }
        if (!found) {
          return common::Result<TaskDetailRecord>::Failure(
              "task_not_found", "task not found");
        }
        TaskDetailRecord detail;
        detail.task = task;
        if (!task.owner_session.empty()) {
          ManagedSessionRecord session;
          bool session_found = false;
          if (!LoadManagedSessionById(db, task.owner_session, &session,
                                      &session_found, &ec)) {
            return common::Result<TaskDetailRecord>::Failure(ec.message());
          }
          if (session_found) {
            detail.has_session = true;
            detail.session.session = std::move(session);
            if (!LoadManagedSessionTurns(db, task.owner_session,
                                         &detail.session.turns, &ec)) {
              return common::Result<TaskDetailRecord>::Failure(ec.message());
            }
          }
        }
        {
          SqliteStatement gates_stmt = PrepareOn(
              db,
              "SELECT id, task_id, machine_id, session_id, operation_json, "
              "risk_reason, state, decided_by, decided_at_ms, created_at_ms "
              "FROM gates WHERE task_id = ? OR "
              "(task_id = 0 AND session_id = ? AND session_id != '') "
              "ORDER BY id DESC LIMIT 100;",
              &ec);
          if (!gates_stmt) {
            return common::Result<TaskDetailRecord>::Failure(ec.message());
          }
          gates_stmt.BindInt64(1, task_id);
          gates_stmt.BindText(2, task.owner_session);
          int rc = SQLITE_OK;
          while ((rc = gates_stmt.Step()) == SQLITE_ROW) {
            detail.gates.push_back(ReadGateRow(gates_stmt));
          }
          if (rc != SQLITE_DONE) {
            return common::Result<TaskDetailRecord>::Failure(
                SqlError(rc).message());
          }
        }
        {
          SqliteStatement alerts_stmt = PrepareOn(
              db,
              AlertSelectSql(
                  "FROM alerts WHERE task_id = ? OR "
                  "(machine_id = ? AND session_id = ? AND session_id != '') "
                  "ORDER BY CASE WHEN state = 'active' THEN 0 ELSE 1 END, "
                  "last_triggered_at_ms DESC, id DESC LIMIT 100;"),
              &ec);
          if (!alerts_stmt) {
            return common::Result<TaskDetailRecord>::Failure(ec.message());
          }
          alerts_stmt.BindInt64(1, task_id);
          alerts_stmt.BindText(2, task.owner_machine);
          alerts_stmt.BindText(3, task.owner_session);
          int rc = SQLITE_OK;
          while ((rc = alerts_stmt.Step()) == SQLITE_ROW) {
            detail.alerts.push_back(ReadAlertRow(alerts_stmt));
          }
          if (rc != SQLITE_DONE) {
            return common::Result<TaskDetailRecord>::Failure(
                SqlError(rc).message());
          }
        }
        return common::Result<TaskDetailRecord>::Success(std::move(detail));
      },
      std::move(complete));
}

void Store::LinkManagedTaskAsync(
    std::int64_t task_id, std::string session_id,
    ResultCompletion<TaskRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<TaskRecord>(
      [task_id, session_id = std::move(session_id), now_ms](
          sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<TaskRecord>::Failure(ec.message());
        }
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, task_id, &task, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "task_not_found", "task not found");
        }
        if (task.execution_mode != protocol::kExecutionModeManaged) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "invalid_state", "task is not a managed task");
        }
        if (IsTerminalTaskState(task.state)) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "invalid_state", "task is already " + task.state);
        }
        ManagedSessionRecord session;
        bool session_found = false;
        if (!LoadManagedSessionById(db, session_id, &session, &session_found,
                                    &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!session_found) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "session_not_found", "managed session not found");
        }
        if (session.state == "provisioning" || session.state == "failed" ||
            (session.workspace.kind == "git" &&
             session.workspace.branch.empty())) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "invalid_state", "managed session is not ready");
        }
        {
          SqliteStatement stmt = PrepareOn(
              db,
              "UPDATE tasks SET owner_machine = ?, owner_session = ?, "
              "branch = ?, state = 'running', updated_at_ms = ? "
              "WHERE id = ? AND state = 'pending';",
              &ec);
          if (!stmt) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
          stmt.BindText(1, session.machine_id);
          stmt.BindText(2, session_id);
          stmt.BindText(3, session.workspace.branch);
          stmt.BindInt64(4, now_ms);
          stmt.BindInt64(5, task_id);
          if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
          if (sqlite3_changes(db) != 1) {
            return RollbackBusinessFailure<TaskRecord>(
                db, "invalid_state", "task state changed");
          }
        }
        TaskRecord updated;
        if (!LoadTaskById(db, task_id, &updated, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<TaskRecord>(db, "updated task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        return common::Result<TaskRecord>::Success(std::move(updated));
      },
      std::move(complete));
}

void Store::UpdateManagedTaskStateAsync(
    std::int64_t task_id, std::string state,
    ResultCompletion<TaskRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<TaskRecord>(
      [task_id, state = std::move(state), now_ms](sqlite3* db) mutable {
        if (state != "failed" && state != "cancelled") {
          return common::Result<TaskRecord>::Failure(
              "invalid_request", "unsupported managed task state");
        }
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<TaskRecord>::Failure(ec.message());
        }
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, task_id, &task, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "task_not_found", "task not found");
        }
        if (task.execution_mode != protocol::kExecutionModeManaged) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "invalid_state", "task is not a managed task");
        }
        if (!IsTerminalTaskState(task.state)) {
          SqliteStatement stmt = PrepareOn(
              db,
              "UPDATE tasks SET state = ?, updated_at_ms = ? "
              "WHERE id = ? AND state NOT IN ('done', 'failed', 'cancelled');",
              &ec);
          if (!stmt) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
          stmt.BindText(1, state);
          stmt.BindInt64(2, now_ms);
          stmt.BindInt64(3, task_id);
          if (!CheckStep(stmt.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
        }
        if (!LoadTaskById(db, task_id, &task, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<TaskRecord>(db, "updated task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        return common::Result<TaskRecord>::Success(std::move(task));
      },
      std::move(complete));
}

void Store::CreatePullRequestAsync(std::int64_t task_id, std::int64_t number,
                                   std::string url, std::string title,
                                   std::string head_branch,
                                   std::string base_branch,
                                   ResultCompletion<TaskRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<TaskRecord>(
      [task_id, number, url = std::move(url), title = std::move(title),
       head_branch = std::move(head_branch),
       base_branch = std::move(base_branch), now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<TaskRecord>::Failure(ec.message());
        }
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, task_id, &task, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "task_not_found", "task not found");
        }
        if (task.pull_request.has_value()) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "pull_request_exists",
              "task already has a pull request");
        }
        if (task.branch.empty()) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "invalid_state", "task has no branch yet");
        }
        PullRequestRecord pull_request;
        pull_request.number = number;
        pull_request.url = url;
        pull_request.state = "open";
        pull_request.title = title;
        pull_request.head_branch = head_branch;
        pull_request.base_branch = base_branch;
        pull_request.created_at_ms = now_ms;
        pull_request.updated_at_ms = now_ms;
        const std::string stored =
            SerializeStoredPullRequest(pull_request);
        SqliteStatement update = PrepareOn(
            db,
            "UPDATE tasks SET pull_request_json = ?, updated_at_ms = ? "
            "WHERE id = ?;",
            &ec);
        if (!update) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        update.BindText(1, stored);
        update.BindInt64(2, now_ms);
        update.BindInt64(3, task_id);
        if (!CheckStep(update.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (sqlite3_changes(db) != 1) {
          return RollbackDbFailure<TaskRecord>(
              db, "task update did not affect a row");
        }
        TaskRecord updated;
        if (!LoadTaskById(db, task_id, &updated, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<TaskRecord>(db, "updated task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        return common::Result<TaskRecord>::Success(std::move(updated));
      },
      std::move(complete));
}

void Store::RefreshPullRequestAsync(std::int64_t task_id,
                                    PullRequestStateUpdate update,
                                    ResultCompletion<TaskRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<TaskRecord>(
      [task_id, update = std::move(update),
       now_ms](sqlite3* db) mutable {
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<TaskRecord>::Failure(ec.message());
        }
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, task_id, &task, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "task_not_found", "task not found");
        }
        if (!task.pull_request.has_value()) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "pull_request_not_found",
              "task has no pull request");
        }
        if (update.state != "open" && update.state != "closed" &&
            update.state != "merged") {
          return RollbackBusinessFailure<TaskRecord>(
              db, "invalid_state", "invalid pull request state");
        }
        PullRequestRecord pull_request = *task.pull_request;
        if (!update.url.empty()) {
          pull_request.url = std::move(update.url);
        }
        if (!update.title.empty()) {
          pull_request.title = std::move(update.title);
        }
        if (!update.head_branch.empty()) {
          pull_request.head_branch = std::move(update.head_branch);
        }
        if (!update.base_branch.empty()) {
          pull_request.base_branch = std::move(update.base_branch);
        }
        pull_request.state = update.state;
        if (pull_request.state == "merged" &&
            !pull_request.merged_at_ms.has_value()) {
          pull_request.merged_at_ms = now_ms;
        }
        pull_request.updated_at_ms = now_ms;
        const std::string stored =
            SerializeStoredPullRequest(pull_request);
        SqliteStatement statement = PrepareOn(
            db,
            "UPDATE tasks SET pull_request_json = ?, updated_at_ms = ? "
            "WHERE id = ?;",
            &ec);
        if (!statement) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        statement.BindText(1, stored);
        statement.BindInt64(2, now_ms);
        statement.BindInt64(3, task_id);
        if (!CheckStep(statement.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (sqlite3_changes(db) != 1) {
          return RollbackDbFailure<TaskRecord>(
              db, "task update did not affect a row");
        }
        TaskRecord updated;
        if (!LoadTaskById(db, task_id, &updated, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<TaskRecord>(db, "updated task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        return common::Result<TaskRecord>::Success(std::move(updated));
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
        struct EligibilityFailure {
          std::string code;
          std::string message;
        };
        auto evaluate_candidate =
            [&](const TaskRecord& candidate, bool require_repo,
                EligibilityFailure* failure) -> common::Result<bool> {
          const std::vector<std::string> missing = MissingCapabilities(
              candidate.required_capabilities, machine_capabilities);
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
          auto conflict_result = FindMachineLeaseConflict(
              db, machine_id, candidate.repo, candidate.path_scope,
              now_ms);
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
          if (task.execution_mode != protocol::kExecutionModeLaunch) {
            return RollbackBusinessFailure<TaskRecord>(
                db, "invalid_state",
                "attach-mode tasks must be attached with an attach code");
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
                "SELECT id FROM tasks WHERE state = 'pending' AND "
                "execution_mode = 'launch' ORDER BY id ASC;",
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

void Store::AttachTaskAsync(std::string machine_id,
                            protocol::AttachSessionRequest request,
                            ResultCompletion<TaskRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<TaskRecord>(
      [machine_id = std::move(machine_id), request = std::move(request),
       now_ms](sqlite3* db) mutable {
        if (request.attach_code.empty()) {
          return common::Result<TaskRecord>::Failure(
              "invalid_request", "attach_code must not be empty");
        }
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<TaskRecord>::Failure(ec.message());
        }
        const std::string attach_code_hash =
            common::Sha256Digest::Compute(request.attach_code).ToHex();
        std::int64_t task_id = 0;
        {
          SqliteStatement find = PrepareOn(
              db,
              "SELECT id FROM tasks WHERE state = 'pending' AND "
              "execution_mode = 'attach' AND attach_code_hash = ? "
              "ORDER BY id ASC LIMIT 1;",
              &ec);
          if (!find) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
          find.BindText(1, attach_code_hash);
          const int rc = find.Step();
          if (rc == SQLITE_ROW) {
            task_id = find.ColumnInt64(0);
          } else if (rc != SQLITE_DONE) {
            return RollbackDbFailure<TaskRecord>(db,
                                                  SqlError(rc).message());
          }
        }
        if (task_id == 0) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "invalid_attach_code",
              "attach code is invalid or already used");
        }
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, task_id, &task, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "invalid_attach_code",
              "attach code is invalid or already used");
        }
        std::vector<std::string> machine_capabilities;
        bool machine_found = false;
        if (!LoadMachineCapabilities(db, machine_id, &machine_capabilities,
                                     &machine_found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!machine_found) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "not_registered", "machine is not registered");
        }
        const std::vector<std::string> missing = MissingCapabilities(
            task.required_capabilities, machine_capabilities);
        if (!missing.empty()) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "capability_missing",
              "worker lacks required capabilities: " + JoinStrings(missing));
        }
        auto conflict_result = FindMachineLeaseConflict(
            db, machine_id, task.repo, task.path_scope, now_ms);
        if (!conflict_result.ok()) {
          return RollbackDbFailure<TaskRecord>(db,
                                                conflict_result.error());
        }
        if (conflict_result.value().has_value()) {
          const LeaseRecord& lease = conflict_result.value().value();
          return RollbackBusinessFailure<TaskRecord>(
              db, "lease_conflict",
              "worker holds conflicting lease " +
                  std::to_string(lease.id) + " for " + lease.path_glob);
        }
        {
          SqliteStatement insert_session = PrepareOn(
              db,
              "INSERT INTO sessions (machine_id, session_id, runtime, label, "
              "state, last_event_ms, acked_seq) VALUES (?, ?, ?, ?, "
              "'active', NULL, 0) ON CONFLICT(machine_id, session_id) "
              "DO NOTHING;",
              &ec);
          if (!insert_session) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
          insert_session.BindText(1, machine_id);
          insert_session.BindText(2, request.session_id);
          insert_session.BindText(3, request.runtime);
          insert_session.BindText(4, request.label);
          if (!CheckStep(insert_session.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
          SqliteStatement update_session = PrepareOn(
              db,
              "UPDATE sessions SET "
              "runtime = CASE WHEN ?1 <> '' THEN ?1 ELSE runtime END, "
              "label = CASE WHEN ?2 <> '' THEN ?2 ELSE label END "
              "WHERE machine_id = ?3 AND session_id = ?4;",
              &ec);
          if (!update_session) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
          update_session.BindText(1, request.runtime);
          update_session.BindText(2, request.label);
          update_session.BindText(3, machine_id);
          update_session.BindText(4, request.session_id);
          if (!CheckStep(update_session.Step(), SQLITE_DONE, &ec)) {
            return RollbackDbFailure<TaskRecord>(db, ec.message());
          }
        }
        const std::string branch =
            "agent/" + machine_id + "-" + std::to_string(task.id);
        SqliteStatement update_task = PrepareOn(
            db,
            "UPDATE tasks SET state = 'claimed', owner_machine = ?, "
            "owner_session = ?, branch = ?, attach_code_hash = '', "
            "updated_at_ms = ? WHERE id = ? AND state = 'pending' AND "
            "attach_code_hash = ?;",
            &ec);
        if (!update_task) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        update_task.BindText(1, machine_id);
        update_task.BindText(2, request.session_id);
        update_task.BindText(3, branch);
        update_task.BindInt64(4, now_ms);
        update_task.BindInt64(5, task.id);
        update_task.BindText(6, attach_code_hash);
        if (!CheckStep(update_task.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (sqlite3_changes(db) != 1) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "invalid_attach_code",
              "attach code is invalid or already used");
        }
        TaskRecord attached;
        if (!LoadTaskById(db, task.id, &attached, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<TaskRecord>(db,
                                                "attached task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        return common::Result<TaskRecord>::Success(std::move(attached));
      },
      std::move(complete));
}

void Store::RotateAttachCodeAsync(std::int64_t task_id,
                                  std::string attach_code_hash,
                                  ResultCompletion<TaskRecord> complete) {
  const std::int64_t now_ms = common::NowMillis();
  SubmitDb<TaskRecord>(
      [task_id, attach_code_hash = std::move(attach_code_hash), now_ms](
          sqlite3* db) mutable {
        if (attach_code_hash.empty()) {
          return common::Result<TaskRecord>::Failure(
              "invalid_request", "attach code hash must not be empty");
        }
        ErrorCode ec;
        if (!BeginTransaction(db, &ec)) {
          return common::Result<TaskRecord>::Failure(ec.message());
        }
        TaskRecord task;
        bool found = false;
        if (!LoadTaskById(db, task_id, &task, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackBusinessFailure<TaskRecord>(db, "task_not_found",
                                                      "task not found");
        }
        if (task.execution_mode != protocol::kExecutionModeAttach ||
            task.state != "pending") {
          return RollbackBusinessFailure<TaskRecord>(
              db, "invalid_state",
              "attach code can only be rotated for pending attach tasks");
        }
        SqliteStatement update = PrepareOn(
            db,
            "UPDATE tasks SET attach_code_hash = ?, updated_at_ms = ? "
            "WHERE id = ? AND state = 'pending' AND "
            "execution_mode = 'attach';",
            &ec);
        if (!update) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        update.BindText(1, attach_code_hash);
        update.BindInt64(2, now_ms);
        update.BindInt64(3, task_id);
        if (!CheckStep(update.Step(), SQLITE_DONE, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (sqlite3_changes(db) != 1) {
          return RollbackBusinessFailure<TaskRecord>(
              db, "invalid_state", "task state changed while rotating");
        }
        TaskRecord rotated;
        if (!LoadTaskById(db, task_id, &rotated, &found, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        if (!found) {
          return RollbackDbFailure<TaskRecord>(db,
                                                "rotated task not found");
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<TaskRecord>(db, ec.message());
        }
        return common::Result<TaskRecord>::Success(std::move(rotated));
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
              "'task_cancelled', decided_at_ms = ? WHERE state = 'pending' "
              "AND (task_id = ? OR (task_id = 0 AND session_id = ? AND "
              "session_id != '')) "
              "RETURNING id, task_id, machine_id, session_id, operation_json, "
              "risk_reason, state, decided_by, decided_at_ms, created_at_ms;",
              &ec);
          if (!gates_stmt) {
            return RollbackDbFailure<TaskCancelResult>(db, ec.message());
          }
          gates_stmt.BindInt64(1, now_ms);
          gates_stmt.BindInt64(2, task_id);
          gates_stmt.BindText(
              3, task.execution_mode == protocol::kExecutionModeManaged
                     ? std::string_view(task.owner_session)
                     : std::string_view());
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
        std::optional<LeaseRecord> conflicting_lease;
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
              conflicting_lease = lease;
              break;
            }
          }
          if (!conflicting_lease.has_value() && rc != SQLITE_DONE) {
            ec = SqlError(rc);
            return RollbackDbFailure<LeaseRecord>(db, ec.message());
          }
        }
        if (conflicting_lease.has_value()) {
          const LeaseRecord& lease = *conflicting_lease;
          const std::string message =
              "path glob overlaps lease " + std::to_string(lease.id) +
              " for " + lease.path_glob;
          const std::string requester_session =
              request.session_id.empty() ? task.owner_session
                                         : request.session_id;
          AlertTrigger trigger;
          trigger.type = "lease_conflict";
          trigger.dedupe_key =
              machine_id + "|" + std::to_string(lease.id);
          trigger.machine_id = machine_id;
          trigger.session_id = requester_session;
          trigger.task_id = task.id;
          trigger.branch = task.branch;
          trigger.message =
              "lease attempt conflicts with an active lease";
          trigger.increment_existing = true;
          boost::json::object details;
          details["operation"] = "lease_acquire";
          details["repo"] = request.repo;
          details["path_glob"] = request.path_glob;
          details["requested_ttl_ms"] = request.ttl_ms;
          details["conflicting_lease_id"] = lease.id;
          details["conflicting_path_glob"] = lease.path_glob;
          details["conflicting_holder_machine"] = lease.holder_machine;
          details["conflicting_holder_session"] = lease.holder_session;
          details["conflicting_task_id"] = lease.task_id;
          trigger.details = std::move(details);
          if (!TriggerAlert(db, trigger, now_ms, &ec)) {
            return RollbackDbFailure<LeaseRecord>(db, ec.message());
          }
          if (!CommitTransaction(db, &ec)) {
            return RollbackDbFailure<LeaseRecord>(db, ec.message());
          }
          return common::Result<LeaseRecord>::Failure("lease_conflict",
                                                      message);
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
        if (!BeginTransaction(db, &ec)) {
          return common::Result<LeaseReleaseResult>::Failure(ec.message());
        }
        LeaseReleaseResult result;
        {
          SqliteStatement stmt = PrepareOn(
              db,
              LeaseReturningSql(
                  "UPDATE leases SET state = 'released' "
                  "WHERE holder_machine = ? AND state = 'active' "
                  "AND expires_at_ms > ?"),
              &ec);
          if (!stmt) {
            return RollbackDbFailure<LeaseReleaseResult>(db, ec.message());
          }
          stmt.BindText(1, machine_id);
          stmt.BindInt64(2, now_ms);
          int rc = SQLITE_OK;
          while ((rc = stmt.Step()) == SQLITE_ROW) {
            result.released_leases.push_back(ReadLeaseRow(stmt));
          }
          if (rc != SQLITE_DONE) {
            return RollbackDbFailure<LeaseReleaseResult>(
                db, SqlError(rc).message());
          }
        }
        {
          SqliteStatement stmt = PrepareOn(
              db,
              "UPDATE tasks SET state = 'failed', updated_at_ms = ? "
              "WHERE owner_machine = ? AND execution_mode = 'attach' "
              "AND state IN ('claimed', 'running', 'waiting_gate') "
              "RETURNING id;",
              &ec);
          if (!stmt) {
            return RollbackDbFailure<LeaseReleaseResult>(db, ec.message());
          }
          stmt.BindInt64(1, now_ms);
          stmt.BindText(2, machine_id);
          int rc = SQLITE_OK;
          while ((rc = stmt.Step()) == SQLITE_ROW) {
            result.failed_tasks.push_back(stmt.ColumnInt64(0));
          }
          if (rc != SQLITE_DONE) {
            return RollbackDbFailure<LeaseReleaseResult>(
                db, SqlError(rc).message());
          }
        }
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<LeaseReleaseResult>(db, ec.message());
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
        if (gate.task_id == 0) {
          ManagedSessionRecord session;
          bool found = false;
          if (!LoadManagedSessionById(db, gate.session_id, &session, &found,
                                      &ec)) {
            return RollbackDbFailure<GateDecisionResult>(db, ec.message());
          }
          if (!found) {
            return RollbackBusinessFailure<GateDecisionResult>(
                db, "session_not_found", "managed session not found");
          }
          if (session.machine_id != gate.machine_id) {
            return RollbackBusinessFailure<GateDecisionResult>(
                db, "invalid_state", "gate machine mismatch");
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
          if (!RefreshSessionRunningAfterGateOnDb(db, gate.session_id, now_ms,
                                                  &ec)) {
            return RollbackDbFailure<GateDecisionResult>(db, ec.message());
          }
          GateDecisionResult result;
          if (!LoadGateById(db, gate_id, &result.gate, &found, &ec)) {
            return RollbackDbFailure<GateDecisionResult>(db, ec.message());
          }
          if (!found) {
            return RollbackDbFailure<GateDecisionResult>(
                db, "decided gate not found");
          }
          if (!CommitTransaction(db, &ec)) {
            return RollbackDbFailure<GateDecisionResult>(db, ec.message());
          }
          return common::Result<GateDecisionResult>::Success(
              std::move(result));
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
          if (gate.task_id == 0) {
            if (!RefreshSessionRunningAfterGateOnDb(db, gate.session_id,
                                                    now_ms, &ec)) {
              return RollbackDbFailure<ExpireResult>(db, ec.message());
            }
            continue;
          }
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

void Store::PruneEventsAsync(std::int64_t now_ms,
                             std::int64_t retention_ms,
                             ResultCompletion<int> complete) {
  SubmitDb<int>(
      [now_ms, retention_ms](sqlite3* db) -> common::Result<int> {
        if (retention_ms <= 0 || now_ms <= retention_ms) {
          return common::Result<int>::Success(0);
        }
        const std::int64_t cutoff_ms = now_ms - retention_ms;
        ErrorCode ec;
        {
          SqliteStatement exists_stmt = PrepareOn(
              db,
              "SELECT EXISTS(SELECT 1 FROM events "
              "WHERE received_at_ms < ?);",
              &ec);
          if (!exists_stmt) {
            return common::Result<int>::Failure(ec.message());
          }
          exists_stmt.BindInt64(1, cutoff_ms);
          const int rc = exists_stmt.Step();
          if (rc != SQLITE_ROW) {
            return common::Result<int>::Failure(SqlError(rc).message());
          }
          if (exists_stmt.ColumnInt64(0) == 0) {
            return common::Result<int>::Success(0);
          }
        }
        if (!BeginTransaction(db, &ec)) {
          return common::Result<int>::Failure(ec.message());
        }
        SqliteStatement delete_stmt = PrepareOn(
            db, "DELETE FROM events WHERE received_at_ms < ?;", &ec);
        if (!delete_stmt) {
          return RollbackDbFailure<int>(db, ec.message());
        }
        delete_stmt.BindInt64(1, cutoff_ms);
        const int rc = delete_stmt.Step();
        if (rc != SQLITE_DONE) {
          return RollbackDbFailure<int>(db, SqlError(rc).message());
        }
        const int removed = sqlite3_changes(db);
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<int>(db, ec.message());
        }
        return common::Result<int>::Success(removed);
      },
      std::move(complete));
}

void Store::PruneAgentMessagesAsync(std::int64_t now_ms,
                                    std::int64_t retention_ms,
                                    ResultCompletion<int> complete) {
  SubmitDb<int>(
      [now_ms, retention_ms](sqlite3* db) -> common::Result<int> {
        if (retention_ms <= 0 || now_ms <= retention_ms) {
          return common::Result<int>::Success(0);
        }
        const std::int64_t cutoff_ms = now_ms - retention_ms;
        ErrorCode ec;
        {
          SqliteStatement exists_stmt = PrepareOn(
              db,
              "SELECT EXISTS(SELECT 1 FROM agent_messages "
              "WHERE state = 'consumed' AND consumed_at_ms IS NOT NULL "
              "AND consumed_at_ms < ?);",
              &ec);
          if (!exists_stmt) {
            return common::Result<int>::Failure(ec.message());
          }
          exists_stmt.BindInt64(1, cutoff_ms);
          const int rc = exists_stmt.Step();
          if (rc != SQLITE_ROW) {
            return common::Result<int>::Failure(SqlError(rc).message());
          }
          if (exists_stmt.ColumnInt64(0) == 0) {
            return common::Result<int>::Success(0);
          }
        }
        if (!BeginTransaction(db, &ec)) {
          return common::Result<int>::Failure(ec.message());
        }
        SqliteStatement delete_stmt = PrepareOn(
            db,
            "DELETE FROM agent_messages WHERE state = 'consumed' "
            "AND consumed_at_ms IS NOT NULL AND consumed_at_ms < ?;",
            &ec);
        if (!delete_stmt) {
          return RollbackDbFailure<int>(db, ec.message());
        }
        delete_stmt.BindInt64(1, cutoff_ms);
        const int rc = delete_stmt.Step();
        if (rc != SQLITE_DONE) {
          return RollbackDbFailure<int>(db, SqlError(rc).message());
        }
        const int removed = sqlite3_changes(db);
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<int>(db, ec.message());
        }
        return common::Result<int>::Success(removed);
      },
      std::move(complete));
}

void Store::PruneAlertsAsync(std::int64_t now_ms,
                             std::int64_t retention_ms,
                             ResultCompletion<int> complete) {
  SubmitDb<int>(
      [now_ms, retention_ms](sqlite3* db) -> common::Result<int> {
        if (retention_ms <= 0 || now_ms <= retention_ms) {
          return common::Result<int>::Success(0);
        }
        const std::int64_t cutoff_ms = now_ms - retention_ms;
        ErrorCode ec;
        {
          SqliteStatement exists_stmt = PrepareOn(
              db,
              "SELECT EXISTS(SELECT 1 FROM alerts "
              "WHERE state = 'resolved' AND resolved_at_ms IS NOT NULL "
              "AND resolved_at_ms < ?);",
              &ec);
          if (!exists_stmt) {
            return common::Result<int>::Failure(ec.message());
          }
          exists_stmt.BindInt64(1, cutoff_ms);
          const int rc = exists_stmt.Step();
          if (rc != SQLITE_ROW) {
            return common::Result<int>::Failure(
                SqlError(rc).message());
          }
          if (exists_stmt.ColumnInt64(0) == 0) {
            return common::Result<int>::Success(0);
          }
        }
        if (!BeginTransaction(db, &ec)) {
          return common::Result<int>::Failure(ec.message());
        }
        SqliteStatement delete_stmt = PrepareOn(
            db,
            "DELETE FROM alerts WHERE state = 'resolved' "
            "AND resolved_at_ms IS NOT NULL AND resolved_at_ms < ?;",
            &ec);
        if (!delete_stmt) {
          return RollbackDbFailure<int>(db, ec.message());
        }
        delete_stmt.BindInt64(1, cutoff_ms);
        const int rc = delete_stmt.Step();
        if (rc != SQLITE_DONE) {
          return RollbackDbFailure<int>(db, SqlError(rc).message());
        }
        const int removed = sqlite3_changes(db);
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<int>(db, ec.message());
        }
        return common::Result<int>::Success(removed);
      },
      std::move(complete));
}

void Store::PruneSessionItemsAsync(std::int64_t now_ms,
                                   std::int64_t retention_ms,
                                   ResultCompletion<int> complete) {
  SubmitDb<int>(
      [now_ms, retention_ms](sqlite3* db) -> common::Result<int> {
        if (retention_ms <= 0 || now_ms <= retention_ms) {
          return common::Result<int>::Success(0);
        }
        const std::int64_t cutoff_ms = now_ms - retention_ms;
        ErrorCode ec;
        {
          SqliteStatement exists_stmt = PrepareOn(
              db,
              "SELECT EXISTS(SELECT 1 FROM session_items si "
              "JOIN managed_sessions ms ON ms.session_id = si.session_id "
              "WHERE ms.state IN ('closed', 'lost', 'failed') "
              "AND si.updated_at_ms < ?);",
              &ec);
          if (!exists_stmt) {
            return common::Result<int>::Failure(ec.message());
          }
          exists_stmt.BindInt64(1, cutoff_ms);
          const int rc = exists_stmt.Step();
          if (rc != SQLITE_ROW) {
            return common::Result<int>::Failure(SqlError(rc).message());
          }
          if (exists_stmt.ColumnInt64(0) == 0) {
            return common::Result<int>::Success(0);
          }
        }
        if (!BeginTransaction(db, &ec)) {
          return common::Result<int>::Failure(ec.message());
        }
        SqliteStatement delete_stmt = PrepareOn(
            db,
            "DELETE FROM session_items WHERE updated_at_ms < ? "
            "AND session_id IN (SELECT session_id FROM managed_sessions "
            "WHERE state IN ('closed', 'lost', 'failed'));",
            &ec);
        if (!delete_stmt) {
          return RollbackDbFailure<int>(db, ec.message());
        }
        delete_stmt.BindInt64(1, cutoff_ms);
        const int rc = delete_stmt.Step();
        if (rc != SQLITE_DONE) {
          return RollbackDbFailure<int>(db, SqlError(rc).message());
        }
        const int removed = sqlite3_changes(db);
        if (!CommitTransaction(db, &ec)) {
          return RollbackDbFailure<int>(db, ec.message());
        }
        return common::Result<int>::Success(removed);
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
