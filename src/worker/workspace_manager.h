#ifndef AGENT_HUB_SRC_WORKER_WORKSPACE_MANAGER_H_
#define AGENT_HUB_SRC_WORKER_WORKSPACE_MANAGER_H_

#include <cstdint>
#include <filesystem>
#include <string>

#include <boost/asio/awaitable.hpp>

#include "protocol/messages.h"
#include "worker/config.h"
#include "worker/process_executor.h"

namespace agent_hub::worker {

struct ManagedWorkspaceSpec {
  std::string kind = "git";
  std::int64_t workspace_id = 0;
  std::string machine_id;
  std::string repo_name;
  std::string repo_path;
  std::string base_ref;
  std::string branch;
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

// Resolves a workspace's local directory on the worker from the opaque
// workspace id and advertised metadata. Host paths are never sent to the hub.
struct ResolvedWorkspace {
  bool ok = false;
  std::filesystem::path path;
  std::filesystem::path repo_path;
  std::string error_code;
  std::string error;
};

ResolvedWorkspace ResolveWorkspacePath(const WorkerConfig& config,
                                       std::int64_t workspace_id,
                                       std::string_view workspace_kind,
                                       std::string_view repo);

// Prepares a workspace for a managed session. Git workspaces create/reuse an
// isolated worktree on branch agent/<machine>-w<workspace_id>; scratch
// workspaces create an empty directory outside any repository.
boost::asio::awaitable<ManagedWorkspaceResult> PrepareManagedWorkspace(
    ProcessExecutor* executor, const ManagedWorkspaceSpec& spec);

// Read-only workspace browsing and git inspection. Paths are always
// workspace-relative POSIX paths; resolved symlinks/junctions must remain
// inside the workspace root.
protocol::WorkspaceListResult ListWorkspaceFiles(
    const WorkerConfig& config, const protocol::WorkspaceListRequest& request);
protocol::WorkspaceReadResult ReadWorkspaceFile(
    const WorkerConfig& config, const protocol::WorkspaceReadRequest& request);

boost::asio::awaitable<protocol::WorkspaceGitStatusResult>
ReadWorkspaceGitStatus(ProcessExecutor* executor, const WorkerConfig& config,
                       const protocol::WorkspaceGitStatusRequest& request);

boost::asio::awaitable<protocol::WorkspaceGitDiffResult> ReadWorkspaceGitDiff(
    ProcessExecutor* executor, const WorkerConfig& config,
    const protocol::WorkspaceGitDiffRequest& request);

boost::asio::awaitable<protocol::WorkspaceRemoveResult> RemoveWorkspace(
    ProcessExecutor* executor, const WorkerConfig& config,
    const protocol::WorkspaceRemoveRequest& request);

}  // namespace agent_hub::worker

#endif  // AGENT_HUB_SRC_WORKER_WORKSPACE_MANAGER_H_
