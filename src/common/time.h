#ifndef AGENT_HUB_SRC_COMMON_TIME_H_
#define AGENT_HUB_SRC_COMMON_TIME_H_

#include <chrono>
#include <cstdint>

namespace agent_hub::common {

// Wall-clock milliseconds since the Unix epoch. Only the hub uses this for
// received timestamps; per-session ordering never depends on device clocks.
inline std::int64_t NowMillis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace agent_hub::common

#endif  // AGENT_HUB_SRC_COMMON_TIME_H_
