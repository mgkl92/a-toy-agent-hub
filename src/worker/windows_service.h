#ifndef AGENT_HUB_SRC_WORKER_WINDOWS_SERVICE_H_
#define AGENT_HUB_SRC_WORKER_WINDOWS_SERVICE_H_

namespace agent_hub::worker {

// Runs the worker as a native Windows Service Control Manager service.
// Expects `service <service-name> <working-directory> [run options...]`.
// Returns 2 on platforms without Windows SCM support.
int RunWindowsService(int argc, char** argv);

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_WINDOWS_SERVICE_H_
