#include "hub/sqlite.h"

#include <sqlite3.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace agent_hub::hub {

SqliteStatement::~SqliteStatement() {
  if (stmt_ != nullptr) {
    sqlite3_finalize(stmt_);
  }
}

SqliteStatement::SqliteStatement(SqliteStatement&& other) noexcept
    : stmt_(other.stmt_) {
  other.stmt_ = nullptr;
}

SqliteStatement& SqliteStatement::operator=(SqliteStatement&& other) noexcept {
  if (this != &other) {
    if (stmt_ != nullptr) {
      sqlite3_finalize(stmt_);
    }
    stmt_ = other.stmt_;
    other.stmt_ = nullptr;
  }
  return *this;
}

void SqliteStatement::BindText(int index, std::string_view value) {
  const char* data = value.empty() ? "" : value.data();
  sqlite3_bind_text(stmt_, index, data, static_cast<int>(value.size()),
                    SQLITE_TRANSIENT);
}

void SqliteStatement::BindInt64(int index, std::int64_t value) {
  sqlite3_bind_int64(stmt_, index, value);
}

int SqliteStatement::Step() {
  return sqlite3_step(stmt_);
}

bool SqliteStatement::IsNull(int column) const {
  return sqlite3_column_type(stmt_, column) == SQLITE_NULL;
}

std::string SqliteStatement::ColumnText(int column) const {
  const unsigned char* text = sqlite3_column_text(stmt_, column);
  const int bytes = sqlite3_column_bytes(stmt_, column);
  if (text == nullptr || bytes <= 0) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(text),
                     static_cast<std::size_t>(bytes));
}

std::int64_t SqliteStatement::ColumnInt64(int column) const {
  return sqlite3_column_int64(stmt_, column);
}

SqliteConnection::~SqliteConnection() { Close(); }

bool SqliteConnection::Open(const std::string& path, bool read_only) {
  Close();
  last_error_.clear();
  const int flags = read_only ? SQLITE_OPEN_READONLY
                              : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
  sqlite3* db = nullptr;
  const int rc = sqlite3_open_v2(path.c_str(), &db, flags, nullptr);
  if (rc != SQLITE_OK) {
    if (db != nullptr) {
      last_error_ = sqlite3_errmsg(db);
      sqlite3_close(db);
    } else {
      last_error_ = "sqlite3_open_v2 failed";
    }
    return false;
  }
  db_ = db;
  return true;
}

void SqliteConnection::Close() {
  if (db_ != nullptr) {
    sqlite3_close(db_);
    db_ = nullptr;
  }
}

bool SqliteConnection::Exec(const char* sql, std::string* error) {
  char* message = nullptr;
  const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &message);
  if (rc != SQLITE_OK) {
    if (message != nullptr) {
      last_error_ = message;
      sqlite3_free(message);
    } else {
      last_error_ = sqlite3_errmsg(db_);
    }
    if (error != nullptr) {
      *error = last_error_;
    }
    return false;
  }
  return true;
}

SqliteStatement SqliteConnection::Prepare(std::string_view sql,
                                           std::string* error) {
  sqlite3_stmt* stmt = nullptr;
  const int rc = sqlite3_prepare_v2(db_, sql.data(),
                                    static_cast<int>(sql.size()), &stmt,
                                    nullptr);
  if (rc != SQLITE_OK) {
    last_error_ = sqlite3_errmsg(db_);
    if (error != nullptr) {
      *error = last_error_;
    }
    return SqliteStatement();
  }
  return SqliteStatement(stmt);
}

std::int64_t SqliteConnection::LastInsertRowId() const {
  return sqlite3_last_insert_rowid(db_);
}

int SqliteConnection::Changes() const { return sqlite3_changes(db_); }

}  // namespace agent_hub::hub
