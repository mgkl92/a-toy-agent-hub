#include "common/logging.h"

#include <glog/logging.h>

namespace agent_hub::common {

void InitLogging(const char* program_name) {
  google::InitGoogleLogging(program_name);
  FLAGS_logtostderr = true;
  FLAGS_minloglevel = 0;
}

}  // namespace agent_hub::common
