#include "worker/workspace_manager.h"

#include <filesystem>
#include <string>
#include <system_error>

#include <boost/asio/awaitable.hpp>

#include "worker/git_worktree.h"

namespace agent_hub::worker {
namespace {

namespace asio = boost::asio;

std::string AbsolutePath(const std::string& text, bool* ok) {
  std::error_code ec;
  const std::filesystem::path absolute =
      std::filesystem::absolute(std::filesystem::path(text), ec);
  if (ec) {
    *ok = false;
    return text;
  }
  *ok = true;
  return absolute.lexically_normal().string();
}

}  // namespace

asio::awaitable<ManagedWorkspaceResult> PrepareManagedWorkspace(
    ProcessExecutor* executor, const ManagedWorkspaceSpec& spec) {
  ManagedWorkspaceResult result;
  if (executor == nullptr) {
    result.error_code = "workspace_not_ready";
    result.error = "workspace executor is unavailable";
    co_return result;
  }
  bool root_ok = false;
  const std::string absolute_root = AbsolutePath(spec.worktree_root, &root_ok);
  if (!root_ok) {
    result.error_code = "workspace_not_ready";
    result.error = "failed to resolve worktree root";
    co_return result;
  }
  if (spec.kind == "scratch") {
    const std::filesystem::path path =
        std::filesystem::path(absolute_root) / "scratch" /
        ("w" + std::to_string(spec.workspace_id));
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
      if (!std::filesystem::is_directory(path, ec)) {
        result.error_code = "workspace_not_ready";
        result.error = "scratch workspace path exists and is not a directory";
        co_return result;
      }
      const bool empty = std::filesystem::is_empty(path, ec);
      if (ec || !empty) {
        result.error_code = "workspace_not_ready";
        result.error = "scratch workspace path is not empty";
        co_return result;
      }
    } else {
      std::filesystem::create_directories(path, ec);
      if (ec) {
        result.error_code = "workspace_not_ready";
        result.error = "failed to create scratch workspace: " + ec.message();
        co_return result;
      }
    }
    result.path = path.lexically_normal().string();
    result.ok = true;
    co_return result;
  }
  if (spec.kind != "git") {
    result.error_code = "workspace_not_ready";
    result.error = "unsupported workspace kind: " + spec.kind;
    co_return result;
  }
  if (spec.repo_name.empty() || spec.repo_path.empty()) {
    result.error_code = "repository_unavailable";
    result.error = "repository is not configured on this worker";
    co_return result;
  }
  bool repo_ok = false;
  const std::string absolute_repo = AbsolutePath(spec.repo_path, &repo_ok);
  if (!repo_ok) {
    result.error_code = "repository_unavailable";
    result.error = "failed to resolve configured repository path";
    co_return result;
  }
  auto check = co_await CheckGitRepository(executor, spec.git_command,
                                           absolute_repo);
  if (!check.ok) {
    result.error_code = "workspace_not_ready";
    result.error = check.error;
    co_return result;
  }
  const std::string leaf =
      spec.machine_id + "-w" + std::to_string(spec.workspace_id);
  const std::string branch = "agent/" + leaf;
  const std::string base_ref =
      spec.base_ref.empty() ? "HEAD" : spec.base_ref;
  WorktreeRequest request;
  request.git_command = spec.git_command;
  request.repo_name = spec.repo_name;
  request.repo_path = absolute_repo;
  request.worktree_root = absolute_root;
  request.machine_id = spec.machine_id;
  request.task_id = 0;
  request.worktree_key = leaf;
  request.branch = branch;
  request.base_ref = base_ref;
  auto worktree = co_await PrepareTaskWorktree(executor, request);
  if (!worktree.ok) {
    result.error_code = "git_error";
    result.error = worktree.error;
    co_return result;
  }
  result.path = worktree.path;
  result.branch = branch;
  result.head_commit = worktree.head_commit;
  result.ok = true;
  co_return result;
}

}  // namespace agent_hub::worker
