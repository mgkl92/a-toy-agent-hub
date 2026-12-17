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

boost::asio::awaitable<GitResult> RunGit(ProcessExecutor* executor,
                                         const std::string& git_command,
                                         const std::string& directory,
                                         std::vector<std::string> args) {
  Operation operation;
  operation.argv.push_back(git_command);
  operation.argv.push_back("-C");
  operation.argv.push_back(directory);
  for (std::string& arg : args) {
    operation.argv.push_back(std::move(arg));
  }
  operation.env_overrides["GIT_TERMINAL_PROMPT"] = "0";
  operation.timeout_ms = 60000;
  auto control = std::make_shared<OperationControl>();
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

boost::asio::awaitable<WorktreeResult> PrepareTaskWorktree(
    ProcessExecutor* executor, const WorktreeRequest& request) {
  WorktreeResult result;
  const std::filesystem::path path =
      std::filesystem::path(request.worktree_root) /
      SanitizeComponent(request.repo_name) /
      (SanitizeComponent(request.machine_id) + "-" +
       std::to_string(request.task_id));
  result.path = path.string();

  std::error_code ec;
  if (std::filesystem::exists(path, ec)) {
    if (!std::filesystem::is_directory(path, ec)) {
      result.error = "worktree path exists and is not a directory: " +
                     result.path;
      co_return result;
    }
    auto branch_result =
        co_await RunGit(executor, request.git_command, path.string(),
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
        co_await RunGit(executor, request.git_command, path.string(),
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

  const std::filesystem::path parent = path.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      result.error = "failed to create worktree directory: " + ec.message();
      co_return result;
    }
  }

  const std::string ref_name = "refs/heads/" + request.branch;
  auto branch_exists = co_await RunGit(
      executor, request.git_command, request.repo_path,
      {"show-ref", "--verify", "--quiet", ref_name});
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

}  // namespace agent_hub::worker
