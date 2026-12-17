#ifndef AGENT_HUB_SRC_HUB_SQLITE_H_
#define AGENT_HUB_SRC_HUB_SQLITE_H_

#include <cstdint>
#include <string>
#include <string_view>

#include <sqlite3.h>

namespace agent_hub::hub {

// Thin RAII wrapper around a prepared SQLite statement.
class SqliteStatement {
 public:
  SqliteStatement() = default;
  explicit SqliteStatement(sqlite3_stmt* stmt) : stmt_(stmt) {}
  ~SqliteStatement();

  SqliteStatement(const SqliteStatement&) = delete;
  SqliteStatement& operator=(const SqliteStatement&) = delete;
  SqliteStatement(SqliteStatement&& other) noexcept;
  SqliteStatement& operator=(SqliteStatement&& other) noexcept;

  sqlite3_stmt* get() const { return stmt_; }
  explicit operator bool() const { return stmt_ != nullptr; }

  void BindText(int index, std::string_view value);
  void BindInt64(int index, std::int64_t value);
  // Returns SQLITE_ROW, SQLITE_DONE or an error code.
  int Step();

  bool IsNull(int column) const;
  std::string ColumnText(int column) const;
  std::int64_t ColumnInt64(int column) const;

 private:
  sqlite3_stmt* stmt_ = nullptr;
};

// RAII SQLite connection. No exceptions: every fallible call reports failure
// through its return value and last_error().
class SqliteConnection {
 public:
  SqliteConnection() = default;
  ~SqliteConnection();

  SqliteConnection(const SqliteConnection&) = delete;
  SqliteConnection& operator=(const SqliteConnection&) = delete;

  // Opens `path` read-write (creating it) when `read_only` is false, or
  // read-only when true. Returns true on success.
  bool Open(const std::string& path, bool read_only);
  void Close();
  bool is_open() const { return db_ != nullptr; }

  // Executes one or more SQL statements. Returns true on success.
  bool Exec(const char* sql, std::string* error = nullptr);
  // Prepares a statement; returns a falsy statement and fills `error` on
  // failure.
  SqliteStatement Prepare(std::string_view sql, std::string* error = nullptr);

  std::int64_t LastInsertRowId() const;
  int Changes() const;
  const std::string& last_error() const { return last_error_; }
  sqlite3* get() const { return db_; }

 private:
  sqlite3* db_ = nullptr;
  std::string last_error_;
};

}  // namespace agent_hub::hub

#endif  // AGENT_HUB_SRC_HUB_SQLITE_H_
