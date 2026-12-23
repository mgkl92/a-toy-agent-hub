#ifndef AGENT_HUB_SRC_WORKER_WORKSPACE_MANAGER_H_
#define AGENT_HUB_SRC_WORKER_WORKSPACE_MANAGER_H_

#include <cstdint>
#include <string>

#include <boost/asio/awaitable.hpp>

#include "worker/process_executor.h"

namespace agent_hub::worker {

struct ManagedWorkspaceSpec {
  std::string kind = "git";
  std::int64_t workspace_id = 0;
  std::string machine_id;
  std::string repo_name;
  std::string repo_path;
  std::string base_ref;
  std::string worktree_root;
  std::string git_command;
};

struct ManagedWorkspaceResult {
  bool ok = false;
  std::string path;
  std::string branch;
  std::string head_commit;
  std::string error_code;
  std::string error;
};

// Prepares a workspace for a managed session. Git workspaces create/reuse an
// isolated worktree on branch agent/<machine>-w<workspace_id>; scratch
// workspaces create an empty directory outside any repository.
boost::asio::awaitable<ManagedWorkspaceResult> PrepareManagedWorkspace(
    ProcessExecutor* executor, const ManagedWorkspaceSpec& spec);

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_WORKSPACE_MANAGER_H_
