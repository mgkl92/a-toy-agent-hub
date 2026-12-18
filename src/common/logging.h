#ifndef AGENT_HUB_SRC_COMMON_LOGGING_H_
#define AGENT_HUB_SRC_COMMON_LOGGING_H_

namespace agent_hub::common {

// Initializes glog once per process. Logs go to stderr so that service
// managers (systemd, launchd, Windows SCM) and tests capture them uniformly.
void InitLogging(const char* program_name);

}  // namespace agent_hub::common

#endif  // AGENT_HUB_SRC_COMMON_LOGGING_H_
