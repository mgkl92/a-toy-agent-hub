#include "worker/pi_web_history.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/json.hpp>

namespace agent_hub::worker {
namespace {

namespace fs = std::filesystem;
namespace json = boost::json;

constexpr std::size_t kMaxIndexBytes = 32 * 1024 * 1024;
constexpr std::uint64_t kReverseChunkBytes = 64 * 1024;
constexpr std::uint64_t kMaxScanBytesPerRead = 8 * 1024 * 1024;
constexpr std::uint64_t kMaxLineBytes = 2 * 1024 * 1024;
constexpr std::size_t kMaxTitleBytes = 256;
constexpr std::size_t kMaxPreviewBytes = 512;
constexpr std::size_t kMaxWorkingDirBytes = 4096;

fs::path PathFromUtf8(std::string_view text) {
  const auto* begin = reinterpret_cast<const char8_t*>(text.data());
  return fs::path(std::u8string(begin, begin + text.size()));
}

std::string Utf8FromPath(const fs::path& path, bool generic) {
  const std::u8string text =
      generic ? path.generic_u8string() : path.u8string();
  return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

std::string PathKey(const fs::path& path) {
  std::string key = Utf8FromPath(path, true);
  while (key.size() > 1 && key.back() == '/') {
    key.pop_back();
  }
#ifdef _WIN32
  for (char& c : key) {
    c = static_cast<char>(
        std::tolower(static_cast<unsigned char>(c)));
  }
#endif
  return key;
}

bool IsPathWithin(const fs::path& root, const fs::path& candidate) {
  const std::string root_key = PathKey(root);
  const std::string candidate_key = PathKey(candidate);
  if (root_key.empty()) {
    return false;
  }
  if (candidate_key == root_key) {
    return true;
  }
  return candidate_key.size() > root_key.size() &&
         candidate_key.compare(0, root_key.size(), root_key) == 0 &&
         candidate_key[root_key.size()] == '/';
}

std::size_t Utf8CharLength(unsigned char lead) {
  if (lead < 0x80U) {
    return 1;
  }
  if (lead >= 0xC2U && lead <= 0xDFU) {
    return 2;
  }
  if (lead >= 0xE0U && lead <= 0xEFU) {
    return 3;
  }
  if (lead >= 0xF0U && lead <= 0xF4U) {
    return 4;
  }
  return 1;
}

bool IsUtf8Continuation(unsigned char byte) {
  return (byte & 0xC0U) == 0x80U;
}

// Replaces malformed UTF-8 sequences with U+FFFD so arbitrary Pi Web data
// can be serialized safely into JSON/WebSocket text frames.
std::string SanitizeUtf8(std::string_view text,
                         std::size_t max_bytes = std::string::npos) {
  std::string out;
  out.reserve(std::min(text.size(), max_bytes));
  std::size_t i = 0;
  while (i < text.size()) {
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    if (lead < 0x80U) {
      if (out.size() >= max_bytes) {
        break;
      }
      out.push_back(static_cast<char>(lead));
      ++i;
      continue;
    }
    std::size_t length = 0;
    bool valid = false;
    const std::size_t remaining = text.size() - i;
    if (lead >= 0xC2U && lead <= 0xDFU) {
      length = 2;
      valid = remaining >= length &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 1]));
    } else if (lead == 0xE0U) {
      length = 3;
      valid = remaining >= length &&
              static_cast<unsigned char>(text[i + 1]) >= 0xA0U &&
              static_cast<unsigned char>(text[i + 1]) <= 0xBFU &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 2]));
    } else if ((lead >= 0xE1U && lead <= 0xECU) ||
               (lead >= 0xEEU && lead <= 0xEFU)) {
      length = 3;
      valid = remaining >= length &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 1])) &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 2]));
    } else if (lead == 0xEDU) {
      length = 3;
      valid = remaining >= length &&
              static_cast<unsigned char>(text[i + 1]) >= 0x80U &&
              static_cast<unsigned char>(text[i + 1]) <= 0x9FU &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 2]));
    } else if (lead == 0xF0U) {
      length = 4;
      valid = remaining >= length &&
              static_cast<unsigned char>(text[i + 1]) >= 0x90U &&
              static_cast<unsigned char>(text[i + 1]) <= 0xBFU &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 2])) &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 3]));
    } else if (lead >= 0xF1U && lead <= 0xF3U) {
      length = 4;
      valid = remaining >= length &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 1])) &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 2])) &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 3]));
    } else if (lead == 0xF4U) {
      length = 4;
      valid = remaining >= length &&
              static_cast<unsigned char>(text[i + 1]) >= 0x80U &&
              static_cast<unsigned char>(text[i + 1]) <= 0x8FU &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 2])) &&
              IsUtf8Continuation(static_cast<unsigned char>(text[i + 3]));
    }
    if (valid) {
      if (length > max_bytes - out.size()) {
        break;
      }
      out.append(text.data() + i, length);
      i += length;
    } else {
      if (max_bytes - out.size() < 3) {
        break;
      }
      out.append("\xEF\xBF\xBD");
      ++i;
    }
  }
  return out;
}

std::string TruncateUtf8(std::string_view text, std::size_t max_bytes,
                         bool add_marker, bool* truncated) {
  if (truncated != nullptr) {
    *truncated = false;
  }
  if (text.size() <= max_bytes) {
    return std::string(text);
  }
  if (truncated != nullptr) {
    *truncated = true;
  }
  constexpr std::string_view kMarker = "\n...[truncated]";
  std::size_t limit = max_bytes;
  if (add_marker) {
    if (max_bytes <= kMarker.size()) {
      return std::string(kMarker.substr(0, max_bytes));
    }
    limit = max_bytes - kMarker.size();
  }
  std::size_t cut = limit;
  while (cut > 0 &&
         (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U) {
    --cut;
  }
  std::string result(text.substr(0, cut));
  if (add_marker) {
    result.append(kMarker);
  }
  return result;
}

std::string CollapseWhitespace(std::string_view text,
                               std::size_t max_bytes) {
  std::string collapsed;
  collapsed.reserve(std::min(text.size(), max_bytes));
  bool pending_space = false;
  std::size_t i = 0;
  while (i < text.size()) {
    const unsigned char byte = static_cast<unsigned char>(text[i]);
    if (byte < 0x80U && std::isspace(byte) != 0) {
      pending_space = !collapsed.empty();
      ++i;
      continue;
    }
    std::size_t length = Utf8CharLength(byte);
    if (i + length > text.size()) {
      length = 1;
    }
    const std::size_t needed = length + (pending_space ? 1 : 0);
    if (needed > max_bytes - collapsed.size()) {
      break;
    }
    if (pending_space) {
      collapsed.push_back(' ');
      pending_space = false;
    }
    collapsed.append(text.data() + i, length);
    i += length;
  }
  return collapsed;
}

std::string JsonStringOrEmpty(const json::object& object,
                              std::string_view key) {
  const json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_string()) {
    return {};
  }
  return SanitizeUtf8(value->as_string());
}

bool ReadJsonInt64(const json::object& object, std::string_view key,
                   std::int64_t* out) {
  const json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return false;
  }
  if (value->is_int64()) {
    *out = value->get_int64();
    return true;
  }
  if (value->is_uint64() &&
      value->get_uint64() <=
          static_cast<std::uint64_t>(
              std::numeric_limits<std::int64_t>::max())) {
    *out = static_cast<std::int64_t>(value->get_uint64());
    return true;
  }
  return false;
}

bool ParseFixedDigits(std::string_view text, std::size_t pos,
                      std::size_t length, int* out) {
  if (pos + length > text.size() || length == 0) {
    return false;
  }
  int value = 0;
  const char* begin = text.data() + pos;
  const char* end = begin + length;
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc() || ptr != end) {
    return false;
  }
  *out = value;
  return true;
}

std::int64_t DaysFromCivil(int year, unsigned month, unsigned day) {
  const int y = year - (month <= 2 ? 1 : 0);
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy =
      (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<std::int64_t>(era) * 146097 +
         static_cast<std::int64_t>(doe) - 719468;
}

std::int64_t ParseIso8601Ms(std::string_view text) {
  if (text.size() < 19) {
    return -1;
  }
  int year = 0;
  int month = 0;
  int day = 0;
  int hour = 0;
  int minute = 0;
  int second = 0;
  if (!ParseFixedDigits(text, 0, 4, &year) ||
      !ParseFixedDigits(text, 5, 2, &month) ||
      !ParseFixedDigits(text, 8, 2, &day) ||
      !ParseFixedDigits(text, 11, 2, &hour) ||
      !ParseFixedDigits(text, 14, 2, &minute) ||
      !ParseFixedDigits(text, 17, 2, &second)) {
    return -1;
  }
  if (text[4] != '-' || text[7] != '-' ||
      (text[10] != 'T' && text[10] != 't' && text[10] != ' ') ||
      text[13] != ':' || text[16] != ':' || month < 1 || month > 12 ||
      day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 ||
      minute > 59 || second < 0 || second > 60) {
    return -1;
  }
  std::size_t pos = 19;
  int millis = 0;
  if (pos < text.size() && text[pos] == '.') {
    ++pos;
    int digits = 0;
    int scale = 100;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
      if (digits < 3) {
        millis += (text[pos] - '0') * scale;
        scale /= 10;
        digits += 1;
      } else if (digits == 3) {
        // Ignore digits beyond millisecond precision.
      }
      pos += 1;
    }
  }
  int offset_minutes = 0;
  if (pos < text.size()) {
    if (text[pos] == 'Z' || text[pos] == 'z') {
      pos += 1;
    } else if (text[pos] == '+' || text[pos] == '-') {
      const int sign = text[pos] == '-' ? -1 : 1;
      int offset_hours = 0;
      int offset_mins = 0;
      if (!ParseFixedDigits(text, pos + 1, 2, &offset_hours) ||
          pos + 3 >= text.size() || text[pos + 3] != ':' ||
          !ParseFixedDigits(text, pos + 4, 2, &offset_mins)) {
        return -1;
      }
      offset_minutes = sign * (offset_hours * 60 + offset_mins);
      pos += 6;
    }
  }
  const std::int64_t days =
      DaysFromCivil(year, static_cast<unsigned>(month),
                    static_cast<unsigned>(day));
  const std::int64_t seconds_total =
      days * 86400LL + static_cast<std::int64_t>(hour) * 3600LL +
      static_cast<std::int64_t>(minute) * 60LL + second -
      static_cast<std::int64_t>(offset_minutes) * 60LL;
  return seconds_total * 1000LL + millis;
}

std::int64_t ReadJsonTimestampMs(const json::object& object,
                                 std::string_view key) {
  const json::value* value = object.if_contains(key);
  if (value == nullptr) {
    return -1;
  }
  if (value->is_int64()) {
    return value->get_int64();
  }
  if (value->is_uint64() &&
      value->get_uint64() <=
          static_cast<std::uint64_t>(
              std::numeric_limits<std::int64_t>::max())) {
    return static_cast<std::int64_t>(value->get_uint64());
  }
  if (value->is_string()) {
    return ParseIso8601Ms(value->as_string());
  }
  return -1;
}

bool IsSafeHistoryId(std::string_view value) {
  if (value.empty() || value.size() > 128) {
    return false;
  }
  for (const char c : value) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (!((byte >= 'a' && byte <= 'z') ||
          (byte >= 'A' && byte <= 'Z') ||
          (byte >= '0' && byte <= '9') || c == '.' || c == '_' ||
          c == '-')) {
      return false;
    }
  }
  return true;
}

bool ReadFileBounded(const fs::path& path, std::size_t max_bytes,
                     std::string* out) {
  std::error_code ec;
  const std::uintmax_t size = fs::file_size(path, ec);
  if (ec || size > max_bytes) {
    return false;
  }
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return false;
  }
  out->resize(static_cast<std::size_t>(size));
  if (size > 0) {
    file.read(out->data(), static_cast<std::streamsize>(size));
    if (static_cast<std::uintmax_t>(file.gcount()) != size) {
      return false;
    }
  }
  return true;
}

struct HistoryEntry {
  protocol::PiWebHistorySession summary;
  fs::path transcript_path;
};

struct LoadedIndex {
  bool ok = false;
  std::string code;
  std::string message;
  std::vector<HistoryEntry> entries;
};

LoadedIndex LoadHistoryIndex(const WorkerConfig& config) {
  LoadedIndex result;
  if (config.pi_web_dir.empty()) {
    result.code = "history_unavailable";
    result.message = "Pi Web history is not configured on this worker";
    return result;
  }
  std::error_code ec;
  const fs::path root =
      fs::weakly_canonical(PathFromUtf8(config.pi_web_dir), ec);
  if (ec || !fs::is_directory(root, ec) || ec) {
    result.code = "history_unavailable";
    result.message = "Pi Web history directory is unavailable";
    return result;
  }
  const fs::path sessions_root =
      fs::weakly_canonical(root / "sessions", ec);
  if (ec || !fs::is_directory(sessions_root, ec) || ec) {
    result.code = "history_unavailable";
    result.message = "Pi Web history sessions directory is unavailable";
    return result;
  }
  const fs::path index_path = root / "pi-web-session-index.json";
  std::string index_text;
  if (!ReadFileBounded(index_path, kMaxIndexBytes, &index_text)) {
    result.code = "history_unavailable";
    result.message = "Pi Web history index is unavailable";
    return result;
  }
  auto parsed = protocol::ParseJson(index_text);
  if (!parsed.ok()) {
    result.code = "history_unavailable";
    result.message = "Pi Web history index is invalid";
    return result;
  }
  json::value index_value = std::move(parsed).TakeValue();
  if (!index_value.is_object()) {
    result.code = "history_unavailable";
    result.message = "Pi Web history index is invalid";
    return result;
  }
  const json::value* entries_value =
      index_value.as_object().if_contains("entries");
  if (entries_value == nullptr || !entries_value->is_object()) {
    result.code = "history_unavailable";
    result.message = "Pi Web history index is invalid";
    return result;
  }
  std::map<std::string, HistoryEntry> by_id;
  for (const auto& [ignored_key, entry_value] :
       entries_value->as_object()) {
    (void)ignored_key;
    if (!entry_value.is_object()) {
      continue;
    }
    const json::value* info_value =
        entry_value.as_object().if_contains("info");
    if (info_value == nullptr || !info_value->is_object()) {
      continue;
    }
    const json::object& info = info_value->as_object();
    const std::string session_id = JsonStringOrEmpty(info, "id");
    if (!IsSafeHistoryId(session_id) || by_id.contains(session_id)) {
      continue;
    }
    const std::string path_text = JsonStringOrEmpty(info, "path");
    if (path_text.empty()) {
      continue;
    }
    fs::path candidate = PathFromUtf8(path_text);
    if (candidate.is_relative()) {
      candidate = root / candidate;
    }
    candidate = fs::weakly_canonical(candidate, ec);
    if (ec || !IsPathWithin(sessions_root, candidate)) {
      continue;
    }
    if (candidate.extension() != ".jsonl" ||
        !fs::is_regular_file(candidate, ec) || ec) {
      continue;
    }
    HistoryEntry entry;
    entry.transcript_path = candidate;
    entry.summary.session_id = session_id;
    const std::string working_dir = JsonStringOrEmpty(info, "cwd");
    bool working_dir_truncated = false;
    entry.summary.working_dir =
        TruncateUtf8(working_dir, kMaxWorkingDirBytes, false,
                     &working_dir_truncated);
    const std::string preview =
        CollapseWhitespace(JsonStringOrEmpty(info, "firstMessage"),
                           kMaxPreviewBytes);
    entry.summary.preview = preview;
    std::string title =
        CollapseWhitespace(JsonStringOrEmpty(info, "name"), kMaxTitleBytes);
    if (title.empty()) {
      title = CollapseWhitespace(preview, 160);
    }
    bool title_truncated = false;
    entry.summary.title =
        TruncateUtf8(title, kMaxTitleBytes, false, &title_truncated);
    std::int64_t message_count = 0;
    if (ReadJsonInt64(info, "messageCount", &message_count) &&
        message_count > 0) {
      entry.summary.message_count = message_count;
    }
    const std::int64_t created = ReadJsonTimestampMs(info, "created");
    const std::int64_t modified = ReadJsonTimestampMs(info, "modified");
    entry.summary.created_at_ms = created > 0 ? created : 0;
    entry.summary.modified_at_ms = modified > 0 ? modified : 0;
    by_id.emplace(session_id, std::move(entry));
  }
  result.entries.reserve(by_id.size());
  for (auto& [ignored_id, entry] : by_id) {
    (void)ignored_id;
    result.entries.push_back(std::move(entry));
  }
  std::sort(result.entries.begin(), result.entries.end(),
            [](const HistoryEntry& left, const HistoryEntry& right) {
              if (left.summary.modified_at_ms !=
                  right.summary.modified_at_ms) {
                return left.summary.modified_at_ms >
                       right.summary.modified_at_ms;
              }
              return left.summary.session_id < right.summary.session_id;
            });
  result.ok = true;
  return result;
}

class ReverseLineReader {
 public:
  enum class Status {
    kEof,
    kLine,
    kTooLarge,
  };

  ReverseLineReader(std::ifstream* file, std::uint64_t file_size)
      : file_(file), cursor_(file_size) {}

  std::uint64_t cursor() const { return cursor_; }

  Status Next(std::string* line, std::uint64_t* line_start,
              std::uint64_t* boundary_after) {
    line->clear();
    if (cursor_ == 0) {
      return Status::kEof;
    }
    const std::uint64_t boundary = cursor_;
    std::uint64_t line_end = cursor_;
    char last = '\0';
    if (!ReadByte(line_end - 1, &last)) {
      cursor_ = 0;
      return Status::kEof;
    }
    if (last == '\n') {
      --line_end;
    }
    std::uint64_t found_start = 0;
    std::uint64_t search_end = line_end;
    bool found = false;
    char buffer[kReverseChunkBytes];
    while (search_end > 0) {
      const std::uint64_t chunk_start =
          search_end > kReverseChunkBytes
              ? search_end - kReverseChunkBytes
              : 0;
      const std::uint64_t chunk_len = search_end - chunk_start;
      if (!ReadRange(chunk_start, chunk_len, buffer)) {
        cursor_ = 0;
        return Status::kEof;
      }
      for (std::uint64_t i = chunk_len; i > 0; --i) {
        if (buffer[i - 1] == '\n') {
          found_start = chunk_start + i;
          found = true;
          break;
        }
      }
      if (found) {
        break;
      }
      search_end = chunk_start;
    }
    const std::uint64_t start = found ? found_start : 0;
    cursor_ = start;
    if (line_end > start) {
      char before_end = '\0';
      if (!ReadByte(line_end - 1, &before_end)) {
        cursor_ = 0;
        return Status::kEof;
      }
      if (before_end == '\r') {
        --line_end;
      }
    }
    *line_start = start;
    *boundary_after = boundary;
    if (line_end <= start) {
      return Status::kLine;
    }
    const std::uint64_t length = line_end - start;
    if (length > kMaxLineBytes) {
      return Status::kTooLarge;
    }
    line->resize(static_cast<std::size_t>(length));
    if (!ReadRange(start, length, line->data())) {
      cursor_ = 0;
      return Status::kEof;
    }
    return Status::kLine;
  }

 private:
  bool ReadByte(std::uint64_t offset, char* out) {
    return ReadRange(offset, 1, out);
  }

  bool ReadRange(std::uint64_t offset, std::uint64_t length, char* out) {
    if (length == 0) {
      return true;
    }
    file_->clear();
    file_->seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!*file_) {
      return false;
    }
    file_->read(out, static_cast<std::streamsize>(length));
    return static_cast<std::uint64_t>(file_->gcount()) == length;
  }

  std::ifstream* file_;
  std::uint64_t cursor_ = 0;
};

void AppendPart(std::string* target, std::string_view part) {
  if (part.empty()) {
    return;
  }
  if (!target->empty()) {
    target->push_back('\n');
  }
  target->append(part.data(), part.size());
}

void AppendContentParts(const json::value& content, std::string* text,
                        std::string* thinking) {
  if (content.is_string()) {
    AppendPart(text, SanitizeUtf8(content.as_string()));
    return;
  }
  if (!content.is_array()) {
    return;
  }
  for (const json::value& item : content.get_array()) {
    if (item.is_string()) {
      AppendPart(text, SanitizeUtf8(item.as_string()));
      continue;
    }
    if (!item.is_object()) {
      continue;
    }
    const json::object& block = item.as_object();
    const std::string type = JsonStringOrEmpty(block, "type");
    if (type == "text") {
      AppendPart(text, JsonStringOrEmpty(block, "text"));
    } else if (type == "thinking") {
      AppendPart(thinking, JsonStringOrEmpty(block, "thinking"));
    } else if (type == "toolCall") {
      const std::string name = JsonStringOrEmpty(block, "name");
      const std::string call_id = JsonStringOrEmpty(block, "id");
      std::string summary = "[tool_call] ";
      summary.append(name.empty() ? "tool" : name);
      if (!call_id.empty()) {
        summary.append(" (");
        summary.append(call_id);
        summary.append(")");
      }
      const json::value* arguments = block.if_contains("arguments");
      if (arguments != nullptr && !arguments->is_null()) {
        const std::string args_text =
            SanitizeUtf8(protocol::SerializeJson(*arguments));
        bool ignored = false;
        const std::string bounded =
            TruncateUtf8(args_text, 2048, false, &ignored);
        if (!bounded.empty()) {
          summary.push_back('\n');
          summary.append(bounded);
        }
      }
      AppendPart(text, summary);
    } else if (type == "image") {
      AppendPart(text, "[image]");
    } else {
      AppendPart(text, JsonStringOrEmpty(block, "text"));
    }
  }
}

std::string MapRole(std::string_view role) {
  if (role == "user") {
    return "user";
  }
  if (role == "assistant") {
    return "assistant";
  }
  if (role == "toolResult") {
    return "tool";
  }
  if (role == "system") {
    return "system";
  }
  if (role == "bashExecution") {
    return "bash";
  }
  if (role.empty() || role.size() > 32) {
    return "other";
  }
  for (const char c : role) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (!((byte >= 'a' && byte <= 'z') ||
          (byte >= 'A' && byte <= 'Z') ||
          (byte >= '0' && byte <= '9') || c == '_' || c == '-')) {
      return "other";
    }
  }
  return std::string(role);
}

std::string SystemPromptFallback(const json::object& message) {
  const json::value* sections_value = message.if_contains("sections");
  if (sections_value == nullptr || !sections_value->is_object()) {
    return {};
  }
  const json::object& sections = sections_value->as_object();
  const std::string project_context =
      JsonStringOrEmpty(sections, "project_context");
  if (!project_context.empty()) {
    return project_context;
  }
  return JsonStringOrEmpty(sections, "preamble");
}

std::optional<protocol::PiWebHistoryMessage> TransformHistoryLine(
    std::string_view line, std::uint64_t line_offset) {
  auto parsed = protocol::ParseJson(line);
  if (!parsed.ok()) {
    return std::nullopt;
  }
  json::value value = std::move(parsed).TakeValue();
  if (!value.is_object()) {
    return std::nullopt;
  }
  const json::object& entry = value.as_object();
  const std::string type = JsonStringOrEmpty(entry, "type");
  std::string message_id = JsonStringOrEmpty(entry, "id");
  if (message_id.empty()) {
    message_id = std::to_string(line_offset);
  }
  bool id_truncated = false;
  protocol::PiWebHistoryMessage message;
  message.message_id = TruncateUtf8(message_id, 256, false, &id_truncated);
  std::int64_t timestamp_ms = ReadJsonTimestampMs(entry, "timestamp");
  if (type == "message") {
    const json::value* message_value = entry.if_contains("message");
    if (message_value == nullptr || !message_value->is_object()) {
      return std::nullopt;
    }
    const json::object& raw_message = message_value->as_object();
    const std::string raw_role = JsonStringOrEmpty(raw_message, "role");
    message.role = MapRole(raw_role);
    if (raw_role == "bashExecution") {
      const std::string command =
          JsonStringOrEmpty(raw_message, "command");
      std::string text = "$ ";
      text.append(command);
      const std::string output = JsonStringOrEmpty(raw_message, "output");
      if (!output.empty()) {
        text.push_back('\n');
        text.append(output);
      }
      message.text = std::move(text);
    } else {
      const json::value* content = raw_message.if_contains("content");
      if (content != nullptr) {
        AppendContentParts(*content, &message.text, &message.thinking);
      }
      if (raw_role == "system" && message.text.empty()) {
        message.text = SystemPromptFallback(raw_message);
        if (message.text.empty()) {
          message.text = "[system prompt]";
        }
      }
    }
    message.tool_name = JsonStringOrEmpty(raw_message, "toolName");
    message.tool_call_id = JsonStringOrEmpty(raw_message, "toolCallId");
    const json::value* is_error = raw_message.if_contains("isError");
    if (is_error != nullptr && is_error->is_bool()) {
      message.is_error = is_error->get_bool();
    }
    const std::int64_t message_timestamp =
        ReadJsonTimestampMs(raw_message, "timestamp");
    if (message_timestamp > 0) {
      timestamp_ms = message_timestamp;
    }
  } else if (type == "custom_message") {
    message.role = "custom";
    const json::value* content = entry.if_contains("content");
    if (content != nullptr) {
      AppendContentParts(*content, &message.text, &message.thinking);
    }
    if (message.text.empty()) {
      return std::nullopt;
    }
  } else if (type == "compaction") {
    message.role = "compaction";
    const json::value* content = entry.if_contains("summary");
    if (content != nullptr && content->is_string()) {
      AppendPart(&message.text, SanitizeUtf8(content->as_string()));
    }
    if (message.text.empty()) {
      return std::nullopt;
    }
  } else {
    return std::nullopt;
  }
  message.timestamp_ms = timestamp_ms > 0 ? timestamp_ms : 0;
  bool text_truncated = false;
  message.text = TruncateUtf8(message.text, protocol::kMaxPiWebHistoryTextBytes,
                              true, &text_truncated);
  bool thinking_truncated = false;
  message.thinking =
      TruncateUtf8(message.thinking, protocol::kMaxPiWebHistoryThinkingBytes,
                   true, &thinking_truncated);
  message.truncated = text_truncated || thinking_truncated;
  bool ignored = false;
  message.tool_name =
      TruncateUtf8(message.tool_name, 256, false, &ignored);
  message.tool_call_id =
      TruncateUtf8(message.tool_call_id, 256, false, &ignored);
  return message;
}

protocol::PiWebHistoryReadResult MakeHistoryReadFailure(
    std::string_view session_id, std::string_view code,
    std::string_view message) {
  protocol::PiWebHistoryReadResult result;
  result.ok = false;
  result.code = std::string(code);
  result.message = std::string(message);
  result.session_id = std::string(session_id);
  return result;
}

bool HasEarlierHistoryMessage(std::ifstream* file,
                              std::uint64_t before_offset) {
  if (before_offset == 0) {
    return false;
  }
  ReverseLineReader reader(file, before_offset);
  std::uint64_t scanned_bytes = 0;
  while (true) {
    std::string line;
    std::uint64_t line_start = 0;
    std::uint64_t boundary_after = 0;
    const ReverseLineReader::Status status =
        reader.Next(&line, &line_start, &boundary_after);
    if (status == ReverseLineReader::Status::kEof) {
      return false;
    }
    const std::uint64_t consumed =
        boundary_after > reader.cursor()
            ? boundary_after - reader.cursor()
            : 0;
    if (scanned_bytes + consumed > kMaxScanBytesPerRead) {
      // Do not hide an earlier page when the look-ahead budget runs out.
      return true;
    }
    scanned_bytes += consumed;
    if (status == ReverseLineReader::Status::kTooLarge) {
      continue;
    }
    if (TransformHistoryLine(line, line_start).has_value()) {
      return true;
    }
  }
}

}  // namespace

protocol::PiWebHistoryListResult ListPiWebHistory(
    const WorkerConfig& config,
    const protocol::PiWebHistoryListRequest& request) {
  protocol::PiWebHistoryListResult result;
  result.limit = request.limit;
  result.offset = request.offset;
  LoadedIndex index = LoadHistoryIndex(config);
  if (!index.ok) {
    result.ok = false;
    result.code = std::move(index.code);
    result.message = std::move(index.message);
    return result;
  }
  result.total = static_cast<std::int64_t>(index.entries.size());
  if (request.offset < 0 ||
      static_cast<std::size_t>(request.offset) >= index.entries.size()) {
    result.has_more = false;
    return result;
  }
  const std::size_t start = static_cast<std::size_t>(request.offset);
  const std::size_t requested =
      request.limit > 0 ? static_cast<std::size_t>(request.limit) : 0;
  const std::size_t end =
      std::min(index.entries.size(), start + requested);
  result.sessions.reserve(end - start);
  for (std::size_t i = start; i < end; ++i) {
    result.sessions.push_back(index.entries[i].summary);
  }
  result.has_more = end < index.entries.size();
  return result;
}

protocol::PiWebHistoryReadResult ReadPiWebHistory(
    const WorkerConfig& config,
    const protocol::PiWebHistoryReadRequest& request) {
  LoadedIndex index = LoadHistoryIndex(config);
  if (!index.ok) {
    return MakeHistoryReadFailure(request.session_id, index.code,
                                  index.message);
  }
  const HistoryEntry* target = nullptr;
  for (const HistoryEntry& entry : index.entries) {
    if (entry.summary.session_id == request.session_id) {
      target = &entry;
      break;
    }
  }
  if (target == nullptr) {
    return MakeHistoryReadFailure(request.session_id, "history_not_found",
                                  "Pi Web history session not found");
  }
  std::error_code ec;
  const std::uint64_t file_size =
      static_cast<std::uint64_t>(fs::file_size(target->transcript_path, ec));
  if (ec) {
    return MakeHistoryReadFailure(
        request.session_id, "history_unavailable",
        "Pi Web history transcript is unavailable");
  }
  std::ifstream file(target->transcript_path, std::ios::binary);
  if (!file) {
    return MakeHistoryReadFailure(
        request.session_id, "history_unavailable",
        "Pi Web history transcript is unavailable");
  }
  const std::uint64_t end_offset =
      request.before_offset <= 0
          ? file_size
          : std::min(file_size,
                     static_cast<std::uint64_t>(request.before_offset));
  ReverseLineReader reader(&file, end_offset);
  const int limit = request.limit > 0
                        ? request.limit
                        : protocol::kDefaultPiWebHistoryMessageLimit;
  std::vector<protocol::PiWebHistoryMessage> reversed;
  std::size_t payload_bytes = 0;
  std::uint64_t scanned_bytes = 0;
  std::uint64_t next_before_offset = 0;
  while (static_cast<int>(reversed.size()) < limit) {
    std::string line;
    std::uint64_t line_start = 0;
    std::uint64_t boundary_after = 0;
    const ReverseLineReader::Status status =
        reader.Next(&line, &line_start, &boundary_after);
    if (status == ReverseLineReader::Status::kEof) {
      next_before_offset = 0;
      break;
    }
    const std::uint64_t consumed =
        boundary_after > reader.cursor()
            ? boundary_after - reader.cursor()
            : 0;
    if (scanned_bytes + consumed > kMaxScanBytesPerRead) {
      next_before_offset = boundary_after;
      break;
    }
    scanned_bytes += consumed;
    next_before_offset = reader.cursor();
    if (status == ReverseLineReader::Status::kTooLarge) {
      if (scanned_bytes >= kMaxScanBytesPerRead) {
        break;
      }
      continue;
    }
    std::optional<protocol::PiWebHistoryMessage> message =
        TransformHistoryLine(line, line_start);
    if (!message.has_value()) {
      if (scanned_bytes >= kMaxScanBytesPerRead) {
        break;
      }
      continue;
    }
    const std::size_t message_bytes =
        message->text.size() + message->thinking.size() +
        message->tool_name.size() + message->tool_call_id.size() + 256;
    if (!reversed.empty() &&
        payload_bytes + message_bytes >
            protocol::kMaxPiWebHistoryPageBytes) {
      next_before_offset = boundary_after;
      break;
    }
    payload_bytes += message_bytes;
    reversed.push_back(std::move(*message));
  }
  if (next_before_offset > 0 &&
      !HasEarlierHistoryMessage(&file, next_before_offset)) {
    next_before_offset = 0;
  }
  std::reverse(reversed.begin(), reversed.end());
  protocol::PiWebHistoryReadResult result;
  result.ok = true;
  result.session_id = request.session_id;
  result.title = target->summary.title;
  result.working_dir = target->summary.working_dir;
  result.message_count = target->summary.message_count;
  result.next_before_offset = next_before_offset;
  result.has_more = next_before_offset > 0;
  result.messages = std::move(reversed);
  return result;
}

}  // namespace agent_hub::worker
