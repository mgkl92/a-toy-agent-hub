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

}  // namespace agent_hub::common

#endif  // AGENT_HUB_SRC_COMMON_STRINGS_H_
