#ifndef AGENT_HUB_SRC_WORKER_GIT_WORKTREE_H_
#define AGENT_HUB_SRC_WORKER_GIT_WORKTREE_H_

#include <cstdint>
#include <string>

#include <boost/asio/awaitable.hpp>

#include "worker/process_executor.h"

namespace agent_hub::worker {

struct WorktreeRequest {
  std::string git_command;
  std::string repo_name;
  std::string repo_path;
  std::string worktree_root;
  std::string machine_id;
  std::int64_t task_id = 0;
  std::string branch;
  std::string base_ref;
};

struct WorktreeResult {
  bool ok = false;
  std::string path;
  std::string head_commit;
  std::string error;
};

// Creates or reuses a git worktree for a task branch under the worker's
// worktree root. Runs git directly with argv arrays and never a shell string.
boost::asio::awaitable<WorktreeResult> PrepareTaskWorktree(
    ProcessExecutor* executor, const WorktreeRequest& request);

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_GIT_WORKTREE_H_
