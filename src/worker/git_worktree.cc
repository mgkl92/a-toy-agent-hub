#include "worker/git_worktree.h"

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/use_awaitable.hpp>

#include "common/strings.h"
#include "worker/process_executor.h"

namespace agent_hub::worker {
namespace {

struct GitResult {
  bool launched = false;
  int exit_code = -1;
  std::string output;
  std::string error_output;
  std::string error;
};

std::string Trim(std::string_view text) {
  std::size_t begin = 0;
  while (begin < text.size() &&
         std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

std::string SanitizeComponent(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (std::isalnum(byte) != 0 || c == '.' || c == '_' || c == '-') {
      out.push_back(c);
    } else {
      out.push_back('_');
    }
  }
  if (out.empty() || out == "." || out == "..") {
    return "_";
  }
  return out;
}

enum class WorktreePathState { kMissing, kDirectory, kNotDirectory };

std::string BuildWorktreePath(const WorktreeRequest& request) {
  const std::string leaf =
      !request.worktree_key.empty()
          ? SanitizeComponent(request.worktree_key)
          : SanitizeComponent(request.machine_id) + "-" +
                std::to_string(request.task_id);
  const std::filesystem::path path =
      std::filesystem::path(request.worktree_root) /
      SanitizeComponent(request.repo_name) / leaf;
  return path.string();
}

WorktreePathState InspectWorktreePath(const std::string& text) {
  std::error_code ec;
  const std::filesystem::path path(text);
  if (!std::filesystem::exists(path, ec)) {
    return WorktreePathState::kMissing;
  }
  if (!std::filesystem::is_directory(path, ec)) {
    return WorktreePathState::kNotDirectory;
  }
  return WorktreePathState::kDirectory;
}

bool EnsureWorktreeParent(const std::string& text, std::string* error) {
  const std::filesystem::path parent =
      std::filesystem::path(text).parent_path();
  if (parent.empty()) {
    return true;
  }
  std::error_code ec;
  std::filesystem::create_directories(parent, ec);
  if (ec) {
    *error = "failed to create worktree directory: " + ec.message();
    return false;
  }
  return true;
}

std::string SummarizeError(const GitResult& result) {
  std::string detail = Trim(result.error_output);
  if (detail.empty()) {
    detail = Trim(result.output);
  }
  if (!detail.empty()) {
    if (detail.size() > 400) {
      detail.resize(400);
    }
    return "exit_code=" + std::to_string(result.exit_code) + " " + detail;
  }
  if (!result.error.empty()) {
    return result.error;
  }
  return "exit_code=" + std::to_string(result.exit_code);
}

bool LooksLikeSshRemoteUrl(std::string_view url) {
  if (url.starts_with("ssh://")) {
    return true;
  }
  if (url.starts_with("file://") || url.starts_with("/") ||
      url.starts_with("./") || url.starts_with("../") ||
      url.starts_with(".\\") || url.starts_with("..\\") ||
      url.starts_with("\\\\")) {
    return false;
  }
  if (url.size() >= 3 &&
      std::isalpha(static_cast<unsigned char>(url[0])) != 0 &&
      url[1] == ':' && (url[2] == '/' || url[2] == '\\')) {
    return false;
  }
  const std::size_t colon = url.find(':');
  const std::size_t slash = url.find_first_of("/\\");
  return colon != std::string_view::npos &&
         (slash == std::string_view::npos || colon < slash);
}

std::string BuildSshCommand(const std::string& ssh_command,
                            const std::string& ssh_key) {
  return common::SingleQuoteShell(ssh_command) + " -i " +
         common::SingleQuoteShell(ssh_key) + " -o IdentitiesOnly=yes";
}

boost::asio::awaitable<GitResult> RunGit(
    ProcessExecutor* executor, const std::string& git_command,
    const std::string& directory, std::vector<std::string> args,
    int timeout_ms = 60000,
    std::shared_ptr<OperationControl> control = nullptr,
    bool optional_locks = false) {
  Operation operation;
  operation.argv.push_back(git_command);
  operation.argv.push_back("-C");
  operation.argv.push_back(directory);
  for (std::string& arg : args) {
    operation.argv.push_back(std::move(arg));
  }
  operation.env_overrides["GIT_TERMINAL_PROMPT"] = "0";
  if (optional_locks) {
    operation.env_overrides["GIT_OPTIONAL_LOCKS"] = "0";
  }
  operation.timeout_ms = timeout_ms;
  if (control == nullptr) {
    control = std::make_shared<OperationControl>();
  }
  auto result = co_await executor->Run(std::move(operation), control);
  GitResult git;
  git.launched = result.launched;
  git.exit_code = result.exit_code;
  git.output = std::move(result.stdout_text);
  git.error_output = std::move(result.stderr_text);
  git.error = result.error;
  co_return git;
}

}  // namespace

boost::asio::awaitable<RepositoryCheckResult> CheckGitRepository(
    ProcessExecutor* executor, const std::string& git_command,
    const std::string& repo_path) {
  RepositoryCheckResult result;
  std::error_code ec;
  if (!std::filesystem::is_directory(repo_path, ec)) {
    result.error = "repository path does not exist or is not a directory";
    co_return result;
  }
  auto checked = co_await RunGit(
      executor, git_command, repo_path,
      {"rev-parse", "--is-inside-work-tree"}, 15000);
  if (!checked.launched || checked.exit_code != 0 ||
      Trim(checked.output) != "true") {
    result.error = "repository is not a Git working tree: " +
                   SummarizeError(checked);
    co_return result;
  }
  result.ok = true;
  co_return result;
}

boost::asio::awaitable<WorktreeResult> PrepareTaskWorktree(
    ProcessExecutor* executor, const WorktreeRequest& request) {
  WorktreeResult result;
  result.path = BuildWorktreePath(request);

  const WorktreePathState path_state = InspectWorktreePath(result.path);
  if (path_state != WorktreePathState::kMissing) {
    if (path_state != WorktreePathState::kDirectory) {
      result.error = "worktree path exists and is not a directory: " +
                     result.path;
      co_return result;
    }
    auto branch_result =
        co_await RunGit(executor, request.git_command, result.path,
                        {"rev-parse", "--abbrev-ref", "HEAD"});
    if (!branch_result.launched || branch_result.exit_code != 0) {
      result.error = "existing worktree is not valid: " +
                     SummarizeError(branch_result);
      co_return result;
    }
    const std::string current = Trim(branch_result.output);
    if (current != request.branch) {
      result.error = "existing worktree is on branch " + current +
                     ", expected " + request.branch;
      co_return result;
    }
    auto head_result =
        co_await RunGit(executor, request.git_command, result.path,
                        {"rev-parse", "HEAD"});
    if (!head_result.launched || head_result.exit_code != 0) {
      result.error = "failed to read worktree head: " +
                     SummarizeError(head_result);
      co_return result;
    }
    result.head_commit = Trim(head_result.output);
    result.ok = true;
    co_return result;
  }

  if (!EnsureWorktreeParent(result.path, &result.error)) {
    co_return result;
  }

  const std::string ref_name = "refs/heads/" + request.branch;
  std::vector<std::string> branch_exists_args = {
      "show-ref", "--verify", "--quiet", ref_name};
  auto branch_exists = co_await RunGit(
      executor, request.git_command, request.repo_path,
      std::move(branch_exists_args));
  if (!branch_exists.launched) {
    result.error = "failed to inspect repository branches: " +
                   SummarizeError(branch_exists);
    co_return result;
  }
  if (branch_exists.exit_code != 0 && branch_exists.exit_code != 1) {
    result.error = "failed to inspect repository branches: " +
                   SummarizeError(branch_exists);
    co_return result;
  }

  std::vector<std::string> add_args = {"worktree", "add"};
  if (branch_exists.exit_code == 0) {
    add_args.push_back(result.path);
    add_args.push_back(request.branch);
  } else {
    add_args.push_back("-b");
    add_args.push_back(request.branch);
    add_args.push_back(result.path);
    add_args.push_back(request.base_ref);
  }
  auto add_result = co_await RunGit(executor, request.git_command,
                                    request.repo_path, std::move(add_args));
  if (!add_result.launched || add_result.exit_code != 0) {
    result.error = "git worktree add failed: " + SummarizeError(add_result);
    co_return result;
  }

  auto head_result =
      co_await RunGit(executor, request.git_command, result.path,
                      {"rev-parse", "HEAD"});
  if (!head_result.launched || head_result.exit_code != 0) {
    result.error = "failed to read worktree head: " +
                   SummarizeError(head_result);
    co_return result;
  }
  result.head_commit = Trim(head_result.output);
  result.ok = true;
  co_return result;
}

boost::asio::awaitable<HeadResult> ReadWorktreeHead(
    ProcessExecutor* executor, const std::string& git_command,
    const std::string& worktree_path,
    std::shared_ptr<OperationControl> control) {
  HeadResult result;
  auto head = co_await RunGit(executor, git_command, worktree_path,
                              {"rev-parse", "HEAD"}, 5000,
                              std::move(control), true);
  if (!head.launched || head.exit_code != 0) {
    result.error = "failed to read worktree head: " + SummarizeError(head);
    co_return result;
  }
  result.head_commit = Trim(head.output);
  if (result.head_commit.empty()) {
    result.error = "worktree head is empty";
    co_return result;
  }
  result.ok = true;
  co_return result;
}

boost::asio::awaitable<PushResult> PushTaskBranch(
    ProcessExecutor* executor, const PushRequest& request,
    std::shared_ptr<OperationControl> control) {
  PushResult result;
  if (request.remote.empty()) {
    result.error = "push remote is not configured";
    co_return result;
  }
  if (control == nullptr) {
    control = std::make_shared<OperationControl>();
  }
  std::vector<std::string> remote_args = {
      "remote", "get-url", request.remote};
  auto remote_url = co_await RunGit(
      executor, request.git_command, request.worktree_path,
      std::move(remote_args), 5000, control, true);
  if (!remote_url.launched || remote_url.exit_code != 0) {
    result.error =
        "failed to resolve push remote: " + SummarizeError(remote_url);
    co_return result;
  }
  if (request.ssh_command.empty() &&
      LooksLikeSshRemoteUrl(Trim(remote_url.output))) {
    result.error =
        "ssh push remote requires --git-ssh-command and --git-ssh-key";
    co_return result;
  }
  auto head = co_await ReadWorktreeHead(executor, request.git_command,
                                        request.worktree_path, control);
  if (!head.ok) {
    result.error = head.error;
    co_return result;
  }
  result.head_commit = head.head_commit;

  std::vector<std::string> args;
  if (!request.ssh_command.empty()) {
    args.push_back("-c");
    args.push_back("core.sshCommand=" +
                   BuildSshCommand(request.ssh_command, request.ssh_key));
  }
  args.push_back("push");
  args.push_back(request.remote);
  args.push_back("refs/heads/" + request.branch + ":refs/heads/" +
                 request.branch);
  auto pushed = co_await RunGit(executor, request.git_command,
                                request.worktree_path, std::move(args),
                                60000, control);
  if (!pushed.launched || pushed.exit_code != 0) {
    result.error = "git push failed: " + SummarizeError(pushed);
    co_return result;
  }
  result.ok = true;
  co_return result;
}

}  // namespace agent_hub::worker
