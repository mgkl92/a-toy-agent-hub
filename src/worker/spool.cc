#include "worker/spool.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/json.hpp>
#include <boost/json/object.hpp>
#include <glog/logging.h>

#include "protocol/messages.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace agent_hub::worker {
namespace {

constexpr std::uint32_t kMaxRecordBytes = 16 * 1024 * 1024;
constexpr std::int64_t kSequenceLimit =
    std::numeric_limits<std::int64_t>::max();

boost::json::object MakeEventRecord(const SpoolEvent& event) {
  boost::json::object record;
  record["op"] = "event";
  record["session_id"] = event.session_id;
  record["seq"] = event.seq;
  record["event_type"] = event.event_type;
  record["payload"] = event.payload;
  return record;
}

std::string EncodeRecord(const boost::json::object& object) {
  const std::string payload =
      protocol::SerializeJson(boost::json::value(object));
  const std::uint32_t length = static_cast<std::uint32_t>(payload.size());
  std::string record;
  record.resize(4 + payload.size());
  record[0] = static_cast<char>((length >> 24) & 0xff);
  record[1] = static_cast<char>((length >> 16) & 0xff);
  record[2] = static_cast<char>((length >> 8) & 0xff);
  record[3] = static_cast<char>(length & 0xff);
  for (std::size_t i = 0; i < payload.size(); ++i) {
    record[4 + i] = payload[i];
  }
  return record;
}

bool ReplaceFile(const std::filesystem::path& source,
                 const std::filesystem::path& destination,
                 std::error_code* ec) {
#ifdef _WIN32
  const std::wstring source_wide = source.wstring();
  const std::wstring destination_wide = destination.wstring();
  if (MoveFileExW(source_wide.c_str(), destination_wide.c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
    *ec = std::error_code(static_cast<int>(GetLastError()),
                          std::system_category());
    return false;
  }
  return true;
#else
  std::filesystem::rename(source, destination, *ec);
  return !*ec;
#endif
}

}  // namespace

Spool::Spool(std::string path, std::size_t max_bytes)
    : path_(std::move(path)), max_bytes_(max_bytes) {}

Spool::~Spool() { Close(); }

void Spool::Close() {
  opened_ = false;
  pending_.clear();
  next_seq_.clear();
  size_bytes_ = 0;
}

bool Spool::Open(std::string* error) {
  Close();
  const std::filesystem::path path(path_);
  if (path.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      *error = "failed to create spool directory: " + ec.message();
      return false;
    }
  }
  std::error_code exists_ec;
  if (!std::filesystem::exists(path, exists_ec)) {
    if (exists_ec) {
      *error = "failed to inspect spool: " + exists_ec.message();
      return false;
    }
    opened_ = true;
    size_bytes_ = 0;
    return true;
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    *error = "failed to open spool for reading";
    return false;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff end = input.tellg();
  if (end < 0) {
    *error = "failed to determine spool size";
    return false;
  }
  input.seekg(0, std::ios::beg);
  const std::uint64_t file_size = static_cast<std::uint64_t>(end);
  if (file_size > std::numeric_limits<std::size_t>::max()) {
    *error = "spool file is too large for this platform";
    return false;
  }
  std::uint64_t offset = 0;
  bool truncated = false;
  while (offset < file_size) {
    if (file_size - offset < 4) {
      truncated = true;
      break;
    }
    unsigned char header[4] = {};
    input.read(reinterpret_cast<char*>(header), sizeof(header));
    if (!input) {
      truncated = true;
      break;
    }
    const std::uint32_t length =
        (static_cast<std::uint32_t>(header[0]) << 24) |
        (static_cast<std::uint32_t>(header[1]) << 16) |
        (static_cast<std::uint32_t>(header[2]) << 8) |
        static_cast<std::uint32_t>(header[3]);
    if (length == 0 || length > kMaxRecordBytes) {
      *error = "corrupt spool record length";
      return false;
    }
    if (file_size - offset - 4 < length) {
      truncated = true;
      break;
    }
    std::string payload(length, '\0');
    input.read(payload.data(), static_cast<std::streamsize>(length));
    if (!input) {
      truncated = true;
      break;
    }
    auto parsed = protocol::ParseJson(payload);
    if (!parsed.ok()) {
      *error = "corrupt spool record JSON: " + parsed.error();
      return false;
    }
    boost::json::value value = std::move(parsed).TakeValue();
    if (!value.is_object()) {
      *error = "corrupt spool record: expected a JSON object";
      return false;
    }
    const boost::json::object& object = value.as_object();
    auto op = protocol::GetStringField(object, "op");
    if (!op.ok()) {
      *error = "corrupt spool record: missing op";
      return false;
    }
    if (op.value() == "next_seq") {
      auto session_id = protocol::GetStringField(object, "session_id");
      auto next_seq = protocol::GetInt64Field(object, "next_seq");
      if (!session_id.ok() || session_id.value().empty() || !next_seq.ok() ||
          next_seq.value() < 1 || next_seq.value() > kSequenceLimit) {
        *error = "corrupt spool next_seq record";
        return false;
      }
      const std::int64_t& current = next_seq_[session_id.value()];
      next_seq_[session_id.value()] =
          std::max(current, next_seq.value());
    } else if (op.value() == "event") {
      SpoolEvent event;
      auto session_id = protocol::GetStringField(object, "session_id");
      auto seq = protocol::GetInt64Field(object, "seq");
      auto event_type = protocol::GetStringField(object, "event_type");
      if (!session_id.ok() || session_id.value().empty() || !seq.ok() ||
          seq.value() < 1 || seq.value() >= kSequenceLimit ||
          !event_type.ok() || event_type.value().empty()) {
        *error = "corrupt spool event record";
        return false;
      }
      event.session_id = std::move(session_id.value());
      event.seq = seq.value();
      event.event_type = std::move(event_type.value());
      const boost::json::value* payload = object.if_contains("payload");
      if (payload != nullptr) {
        event.payload = *payload;
      }
      pending_[event.session_id][event.seq] = event;
      const std::int64_t& current = next_seq_[event.session_id];
      next_seq_[event.session_id] =
          std::max(current, static_cast<std::int64_t>(event.seq + 1));
    } else if (op.value() == "ack") {
      auto session_id = protocol::GetStringField(object, "session_id");
      auto seq = protocol::GetInt64Field(object, "seq");
      if (!session_id.ok() || session_id.value().empty() || !seq.ok() ||
          seq.value() < 1 || seq.value() >= kSequenceLimit) {
        *error = "corrupt spool ack record";
        return false;
      }
      EraseAcknowledged(session_id.value(), seq.value());
      const std::int64_t& current = next_seq_[session_id.value()];
      next_seq_[session_id.value()] =
          std::max(current, static_cast<std::int64_t>(seq.value() + 1));
    } else {
      *error = "corrupt spool record: unknown op";
      return false;
    }
    offset += 4 + length;
  }
  if (truncated) {
    LOG(WARNING) << "truncating partial trailing spool record at offset "
                 << offset;
    std::error_code ec;
    std::filesystem::resize_file(path, static_cast<std::uintmax_t>(offset),
                                 ec);
    if (ec) {
      *error = "failed to trim partial spool record: " + ec.message();
      return false;
    }
  }
  size_bytes_ = static_cast<std::size_t>(offset);
  opened_ = true;
  return true;
}

bool Spool::AppendRecord(const std::string& record, std::string* error) {
  std::ofstream output(path_, std::ios::binary | std::ios::app);
  if (!output) {
    *error = "failed to open spool for appending";
    return false;
  }
  output.write(record.data(), static_cast<std::streamsize>(record.size()));
  output.flush();
  if (!output) {
    *error = "failed to append to spool";
    return false;
  }
  return true;
}

common::Result<SpoolEvent> Spool::Append(std::string session_id,
                                         std::string event_type,
                                         boost::json::value payload) {
  if (!opened_) {
    return common::Result<SpoolEvent>::Failure("spool is not open");
  }
  if (session_id.empty() || event_type.empty()) {
    return common::Result<SpoolEvent>::Failure(
        "session_id and event_type must not be empty");
  }
  SpoolEvent event;
  event.session_id = std::move(session_id);
  event.event_type = std::move(event_type);
  event.payload = std::move(payload);
  std::int64_t& next_seq = next_seq_[event.session_id];
  if (next_seq < 1) {
    next_seq = 1;
  }
  if (next_seq >= kSequenceLimit) {
    return common::Result<SpoolEvent>::Failure("session sequence exhausted");
  }
  event.seq = next_seq;

  const std::string encoded = EncodeRecord(MakeEventRecord(event));
  if (encoded.size() > max_bytes_ ||
      size_bytes_ > max_bytes_ - encoded.size()) {
    return common::Result<SpoolEvent>::Failure(kSpoolFullError);
  }
  std::string error;
  if (!AppendRecord(encoded, &error)) {
    std::error_code truncate_ec;
    std::filesystem::resize_file(path_, size_bytes_, truncate_ec);
    if (truncate_ec) {
      opened_ = false;
    }
    return common::Result<SpoolEvent>::Failure(error);
  }
  size_bytes_ += encoded.size();
  ++next_seq;
  const std::int64_t assigned_seq = event.seq;
  pending_[event.session_id][assigned_seq] = event;
  return common::Result<SpoolEvent>::Success(std::move(event));
}

void Spool::Acknowledge(std::string_view session_id, std::int64_t acked_seq) {
  if (acked_seq <= 0) {
    return;
  }
  const bool removed =
      EraseAcknowledged(std::string(session_id), acked_seq);
  bool next_seq_changed = false;
  auto next_it = next_seq_.find(std::string(session_id));
  if (next_it != next_seq_.end() && next_it->second <= acked_seq) {
    next_it->second =
        acked_seq < kSequenceLimit ? acked_seq + 1 : kSequenceLimit;
    next_seq_changed = true;
  }
  if (!removed && !next_seq_changed) {
    return;
  }

  std::string error;
  const bool should_compact =
      pending_.empty() || size_bytes_ > max_bytes_ / 2;
  bool stored = false;
  if (!should_compact) {
    boost::json::object record;
    record["op"] = "ack";
    record["session_id"] = session_id;
    record["seq"] = acked_seq;
    const std::string encoded = EncodeRecord(record);
    if (encoded.size() <= max_bytes_ &&
        size_bytes_ <= max_bytes_ - encoded.size() &&
        AppendRecord(encoded, &error)) {
      size_bytes_ += encoded.size();
      stored = true;
    }
  }
  if (!stored) {
    if (!Compact(&error)) {
      LOG(WARNING) << "failed to compact spool: " << error;
    }
  }
}

bool Spool::EraseAcknowledged(const std::string& session_id,
                              std::int64_t acked_seq) {
  auto session_it = pending_.find(session_id);
  if (session_it == pending_.end()) {
    return false;
  }
  bool removed = false;
  auto& events = session_it->second;
  for (auto it = events.begin();
       it != events.end() && it->first <= acked_seq;) {
    it = events.erase(it);
    removed = true;
  }
  if (events.empty()) {
    pending_.erase(session_it);
  }
  return removed;
}

bool Spool::Compact(std::string* error) {
  const std::filesystem::path path(path_);
  std::filesystem::path temp_path = path;
  temp_path += ".tmp";
  std::ofstream output(temp_path, std::ios::binary | std::ios::trunc);
  if (!output) {
    *error = "failed to create temporary spool file";
    return false;
  }
  std::size_t new_size = 0;
  auto write_object = [&](const boost::json::object& object) -> bool {
    const std::string encoded = EncodeRecord(object);
    output.write(encoded.data(),
                 static_cast<std::streamsize>(encoded.size()));
    if (!output) {
      return false;
    }
    new_size += encoded.size();
    return true;
  };
  for (const auto& [session_id, next_seq] : next_seq_) {
    if (next_seq <= 1) {
      continue;
    }
    boost::json::object record;
    record["op"] = "next_seq";
    record["session_id"] = session_id;
    record["next_seq"] = next_seq;
    if (!write_object(record)) {
      *error = "failed to write compacted spool";
      output.close();
      std::error_code remove_ec;
      std::filesystem::remove(temp_path, remove_ec);
      return false;
    }
  }
  for (const auto& [session_id, events] : pending_) {
    (void)session_id;
    for (const auto& [seq, event] : events) {
      (void)seq;
      if (!write_object(MakeEventRecord(event))) {
        *error = "failed to write compacted spool";
        output.close();
        std::error_code remove_ec;
        std::filesystem::remove(temp_path, remove_ec);
        return false;
      }
    }
  }
  output.flush();
  const bool write_ok = static_cast<bool>(output);
  output.close();
  if (!write_ok) {
    *error = "failed to flush compacted spool";
    std::error_code remove_ec;
    std::filesystem::remove(temp_path, remove_ec);
    return false;
  }
  std::error_code ec;
  if (!ReplaceFile(temp_path, path, &ec)) {
    *error = "failed to replace spool: " + ec.message();
    std::error_code remove_ec;
    std::filesystem::remove(temp_path, remove_ec);
    return false;
  }
  size_bytes_ = new_size;
  return true;
}

std::vector<SpoolEvent> Spool::Pending() const {
  std::vector<SpoolEvent> events;
  for (const auto& [session_id, session_events] : pending_) {
    (void)session_id;
    for (const auto& [seq, event] : session_events) {
      (void)seq;
      events.push_back(event);
    }
  }
  return events;
}

std::map<std::string, std::int64_t> Spool::ResumeCursors() const {
  std::map<std::string, std::int64_t> cursors;
  for (const auto& [session_id, next_seq] : next_seq_) {
    std::int64_t cursor = next_seq > 1 ? next_seq - 1 : 0;
    const auto pending_it = pending_.find(session_id);
    if (pending_it != pending_.end() && !pending_it->second.empty()) {
      cursor = pending_it->second.begin()->first - 1;
    }
    if (cursor > 0) {
      cursors[session_id] = cursor;
    }
  }
  return cursors;
}

}  // namespace agent_hub::worker
