#ifndef AGENT_HUB_SRC_WORKER_GIT_WORKTREE_H_
#define AGENT_HUB_SRC_WORKER_GIT_WORKTREE_H_

#include <cstdint>
#include <memory>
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
  std::string worktree_key;
  std::string branch;
  std::string base_ref;
};

struct WorktreeResult {
  bool ok = false;
  std::string path;
  std::string head_commit;
  std::string error_code;
  std::string error;
};

struct RepositoryCheckResult {
  bool ok = false;
  std::string error;
};

struct HeadResult {
  bool ok = false;
  std::string head_commit;
  std::string error;
};

struct PushRequest {
  std::string git_command;
  std::string worktree_path;
  std::string remote;
  std::string branch;
  std::string ssh_command;
  std::string ssh_key;
};

struct PushResult {
  bool ok = false;
  std::string head_commit;
  std::string error;
};

boost::asio::awaitable<RepositoryCheckResult> CheckGitRepository(
    ProcessExecutor* executor, const std::string& git_command,
    const std::string& repo_path);

// Creates or reuses a git worktree for a task branch under the worker's
// worktree root. Runs git directly with argv arrays and never a shell string.
boost::asio::awaitable<WorktreeResult> PrepareTaskWorktree(
    ProcessExecutor* executor, const WorktreeRequest& request);

// Reads the current HEAD commit of a worktree without taking optional locks.
boost::asio::awaitable<HeadResult> ReadWorktreeHead(
    ProcessExecutor* executor, const std::string& git_command,
    const std::string& worktree_path,
    std::shared_ptr<OperationControl> control = nullptr);

// Pushes a task branch to its configured remote. When an SSH command and key
// are configured, every push uses an explicit core.sshCommand argument with
// IdentitiesOnly=yes and never depends on an agent or credential helper.
boost::asio::awaitable<PushResult> PushTaskBranch(
    ProcessExecutor* executor, const PushRequest& request,
    std::shared_ptr<OperationControl> control = nullptr);

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_GIT_WORKTREE_H_
