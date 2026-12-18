#ifndef AGENT_HUB_SRC_COMMON_STRINGS_H_
#define AGENT_HUB_SRC_COMMON_STRINGS_H_

#include <cctype>
#include <string>
#include <string_view>

namespace agent_hub::common {

inline std::string AsciiLower(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    c = static_cast<char>(
        std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

inline bool IsValidMachineId(std::string_view text) {
  if (text.empty() || text.front() == '.') {
    return false;
  }
  for (const char c : text) {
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

// Quotes a value as one POSIX shell word using single quotes. Used for
// generated git hook scripts and git core.sshCommand values.
inline std::string SingleQuoteShell(std::string_view value) {
  constexpr char kQuote = '\'';
  std::string out(1, kQuote);
  for (const char c : value) {
    if (c == kQuote) {
      out += R"('\'')";
    } else {
      out.push_back(c);
    }
  }
  out.push_back(kQuote);
  return out;
}

}  // namespace agent_hub::common

#endif  // AGENT_HUB_SRC_COMMON_STRINGS_H_
