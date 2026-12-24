#include "worker/workspace_manager.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/use_awaitable.hpp>

#include "protocol/messages.h"
#include "worker/config.h"
#include "worker/git_worktree.h"
#include "worker/process_executor.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace agent_hub::worker {
namespace {

namespace asio = boost::asio;
namespace fs = std::filesystem;

constexpr std::int64_t kGitStatusTimeoutMs = 4000;
constexpr std::int64_t kGitDiffTimeoutMs = 4000;
constexpr std::int64_t kGitRemoveTimeoutMs = 5000;

std::string AbsolutePath(const std::string& text, bool* ok) {
  std::error_code ec;
  const fs::path absolute = fs::absolute(fs::path(text), ec);
  if (ec) {
    *ok = false;
    return text;
  }
  *ok = true;
  return absolute.lexically_normal().string();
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

bool ComponentEqual(const fs::path& left, const fs::path& right) {
#ifdef _WIN32
  const std::wstring left_native = left.native();
  const std::wstring right_native = right.native();
  if (left_native.size() != right_native.size()) {
    return false;
  }
  for (std::size_t i = 0; i < left_native.size(); ++i) {
    if (std::towlower(left_native[i]) !=
        std::towlower(right_native[i])) {
      return false;
    }
  }
  return true;
#else
  return left.native() == right.native();
#endif
}

bool IsPathWithin(const fs::path& root, const fs::path& target) {
  auto root_it = root.begin();
  auto target_it = target.begin();
  for (; root_it != root.end(); ++root_it, ++target_it) {
    if (target_it == target.end() || !ComponentEqual(*root_it, *target_it)) {
      return false;
    }
  }
  return true;
}

bool HasGitMetadataComponent(const fs::path& root, const fs::path& resolved) {
  if (!IsPathWithin(root, resolved)) {
    return true;
  }
  auto root_it = root.begin();
  auto target_it = resolved.begin();
  for (; root_it != root.end(); ++root_it, ++target_it) {
  }
  const fs::path dot_git(".git");
  for (; target_it != resolved.end(); ++target_it) {
    if (ComponentEqual(*target_it, dot_git)) {
      return true;
    }
  }
  return false;
}

#ifdef _WIN32
bool ResolveExistingOrAncestorWindows(const fs::path& candidate,
                                      fs::path* resolved, bool* exists) {
  std::error_code ec;
  fs::path current = fs::absolute(candidate, ec).lexically_normal();
  if (ec) {
    return false;
  }
  fs::path suffix;
  while (!current.empty()) {
    const DWORD attrs = ::GetFileAttributesW(current.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
      break;
    }
    const fs::path parent = current.parent_path();
    if (parent == current) {
      current.clear();
      break;
    }
    suffix = fs::path(current.filename()) / suffix;
    current = parent;
  }
  if (current.empty()) {
    return false;
  }
  HANDLE handle = ::CreateFileW(
      current.c_str(), 0,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }
  const DWORD needed = ::GetFinalPathNameByHandleW(
      handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (needed == 0) {
    ::CloseHandle(handle);
    return false;
  }
  std::wstring buffer(static_cast<std::size_t>(needed), L'\0');
  const DWORD written = ::GetFinalPathNameByHandleW(
      handle, buffer.data(), static_cast<DWORD>(buffer.size()),
      FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  ::CloseHandle(handle);
  if (written == 0 || written > buffer.size()) {
    return false;
  }
  buffer.resize(written);
  if (buffer.rfind(L"\\\\?\\UNC\\", 0) == 0) {
    buffer = L"\\\\" + buffer.substr(8);
  } else if (buffer.rfind(L"\\\\?\\", 0) == 0) {
    buffer = buffer.substr(4);
  }
  fs::path result(buffer);
  if (!suffix.empty()) {
    result /= suffix;
  }
  *resolved = result.lexically_normal();
  *exists = suffix.empty();
  return true;
}
#endif

bool ResolveCanonicalOrWeak(const fs::path& candidate, fs::path* resolved,
                            bool* exists) {
  std::error_code ec;
  const fs::path absolute = fs::absolute(candidate, ec).lexically_normal();
  if (ec) {
    return false;
  }
#ifdef _WIN32
  if (ResolveExistingOrAncestorWindows(absolute, resolved, exists)) {
    return true;
  }
#endif
  fs::path weak = fs::weakly_canonical(absolute, ec);
  if (ec) {
    return false;
  }
  *resolved = weak.lexically_normal();
  *exists = fs::exists(absolute, ec) && !ec;
  return true;
}

bool IsReparseOrSymlink(const fs::path& path) {
  std::error_code ec;
  const fs::file_status status = fs::symlink_status(path, ec);
  if (!ec && status.type() == fs::file_type::symlink) {
    return true;
  }
#ifdef _WIN32
  const DWORD attrs = ::GetFileAttributesW(path.c_str());
  if (attrs != INVALID_FILE_ATTRIBUTES &&
      (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    return true;
  }
#endif
  return false;
}

bool RemovePathSafely(const fs::path& path) {
  std::error_code ec;
#ifdef _WIN32
  const DWORD attrs = ::GetFileAttributesW(path.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    const DWORD error = ::GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
  }
  if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
      return ::RemoveDirectoryW(path.c_str()) != 0;
    }
    return ::DeleteFileW(path.c_str()) != 0;
  }
  if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    fs::directory_iterator iterator(path, ec);
    if (ec) {
      return false;
    }
    for (const fs::directory_entry& entry : iterator) {
      if (!RemovePathSafely(entry.path())) {
        return false;
      }
    }
    return ::RemoveDirectoryW(path.c_str()) != 0;
  }
  return ::DeleteFileW(path.c_str()) != 0;
#else
  const fs::file_status status = fs::symlink_status(path, ec);
  if (ec) {
    return !fs::exists(path, ec);
  }
  if (status.type() == fs::file_type::symlink) {
    return fs::remove(path, ec) && !ec;
  }
  if (status.type() == fs::file_type::directory) {
    fs::directory_iterator iterator(path, ec);
    if (ec) {
      return false;
    }
    for (const fs::directory_entry& entry : iterator) {
      if (!RemovePathSafely(entry.path())) {
        return false;
      }
    }
    return fs::remove(path, ec) && !ec;
  }
  return fs::remove(path, ec) && !ec;
#endif
}

struct SafeWorkspacePath {
  bool ok = false;
  std::string code;
  std::string message;
  fs::path resolved;
  std::string relative;
};

SafeWorkspacePath ValidateWorkspacePath(const fs::path& workspace_root,
                                        std::string_view raw,
                                        bool allow_empty,
                                        bool require_exists) {
  SafeWorkspacePath result;
  result.resolved = workspace_root;
  if (raw.empty()) {
    if (!allow_empty) {
      result.code = "invalid_request";
      result.message = "path is required";
      return result;
    }
    result.ok = true;
    return result;
  }
  if (raw.size() > protocol::kMaxWorkspacePathBytes) {
    result.code = "invalid_request";
    result.message = "path is too long";
    return result;
  }
  for (const char c : raw) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte == 0 || byte < 0x20 || byte == 0x7f) {
      result.code = "invalid_request";
      result.message = "path contains control characters";
      return result;
    }
    if (c == '\\') {
      result.code = "path_outside_workspace";
      result.message = "backslash path separators are not allowed";
      return result;
    }
    if (c == ':') {
      result.code = "path_outside_workspace";
      result.message = "drive and alternate data stream paths are not allowed";
      return result;
    }
  }
  if (raw.front() == '/') {
    result.code = "path_outside_workspace";
    result.message = "absolute paths are not allowed";
    return result;
  }
  std::vector<std::string> components;
  std::size_t start = 0;
  while (start <= raw.size()) {
    const std::size_t slash = raw.find('/', start);
    const std::string_view component =
        slash == std::string_view::npos
            ? raw.substr(start)
            : raw.substr(start, slash - start);
    if (component.empty()) {
      result.code = "invalid_request";
      result.message = "path must not contain empty components";
      return result;
    }
    if (component == "..") {
      result.code = "path_outside_workspace";
      result.message = "path traversal is not allowed";
      return result;
    }
    if (component == ".") {
      if (slash == std::string_view::npos) {
        break;
      }
      start = slash + 1;
      continue;
    }
    if (component == ".git") {
      result.code = "invalid_request";
      result.message = "git metadata is not accessible";
      return result;
    }
    if (components.size() >= 64) {
      result.code = "invalid_request";
      result.message = "path has too many components";
      return result;
    }
    components.emplace_back(component);
    if (slash == std::string_view::npos) {
      break;
    }
    start = slash + 1;
  }
  fs::path relative_path;
  std::string relative_text;
  for (const std::string& component : components) {
    relative_path /= fs::path(component);
    if (!relative_text.empty()) {
      relative_text.push_back('/');
    }
    relative_text += component;
  }
  fs::path resolved;
  bool exists = false;
  if (!ResolveCanonicalOrWeak(workspace_root / relative_path, &resolved,
                              &exists)) {
    result.code = "path_outside_workspace";
    result.message = "failed to resolve workspace path";
    return result;
  }
  if (!IsPathWithin(workspace_root, resolved)) {
    result.code = "path_outside_workspace";
    result.message = "path escapes the workspace root";
    return result;
  }
  if (HasGitMetadataComponent(workspace_root, resolved)) {
    result.code = "invalid_request";
    result.message = "git metadata is not accessible";
    return result;
  }
  // A dangling symlink may point outside the workspace even though its target
  // cannot be opened; inspect the link target explicitly.
  std::error_code ec;
  const fs::file_status link_status =
      fs::symlink_status(workspace_root / relative_path, ec);
  if (!ec && link_status.type() == fs::file_type::symlink && !exists) {
    const fs::path target =
        fs::read_symlink(workspace_root / relative_path, ec);
    if (!ec) {
      const fs::path absolute_target =
          target.is_absolute()
              ? target
              : (workspace_root / relative_path).parent_path() / target;
      fs::path target_resolved;
      bool target_exists = false;
      if (ResolveCanonicalOrWeak(absolute_target, &target_resolved,
                                 &target_exists) &&
          !IsPathWithin(workspace_root, target_resolved)) {
        result.code = "path_outside_workspace";
        result.message = "path escapes the workspace root";
        return result;
      }
    }
  }
  if (require_exists && !fs::exists(resolved, ec)) {
    result.code = "invalid_request";
    result.message = "path does not exist";
    return result;
  }
  result.ok = true;
  result.resolved = std::move(resolved);
  result.relative = std::move(relative_text);
  return result;
}

ResolvedWorkspace ResolveWorkspaceInternal(WorkerConfig const& config,
                                           std::int64_t workspace_id,
                                           std::string_view kind,
                                           std::string_view repo,
                                           bool require_directory) {
  ResolvedWorkspace result;
  if (workspace_id < 1) {
    result.error_code = "invalid_request";
    result.error = "workspace_id is invalid";
    return result;
  }
  if (kind != "git" && kind != "scratch") {
    result.error_code = "invalid_request";
    result.error = "unsupported workspace kind";
    return result;
  }
  bool root_ok = false;
  const std::string absolute_root =
      AbsolutePath(config.worktree_root, &root_ok);
  if (!root_ok) {
    result.error_code = "workspace_not_ready";
    result.error = "failed to resolve worktree root";
    return result;
  }
  std::error_code ec;
  fs::path canonical_root;
  bool root_exists = false;
  if (!ResolveCanonicalOrWeak(fs::path(absolute_root), &canonical_root,
                              &root_exists)) {
    result.error_code = "workspace_not_ready";
    result.error = "failed to resolve worktree root";
    return result;
  }
  fs::path workspace_path;
  if (kind == "scratch") {
    if (!repo.empty()) {
      result.error_code = "invalid_request";
      result.error = "scratch workspace must not specify repo";
      return result;
    }
    workspace_path =
        fs::path(absolute_root) / "scratch" /
        ("w" + std::to_string(workspace_id));
  } else {
    const std::string repo_name(repo);
    auto repo_it = config.repos.find(repo_name);
    if (repo_it == config.repos.end()) {
      result.error_code = "repository_unavailable";
      result.error = "repository is not configured on this worker";
      return result;
    }
    bool repo_ok = false;
    const std::string absolute_repo =
        AbsolutePath(repo_it->second, &repo_ok);
    if (!repo_ok) {
      result.error_code = "repository_unavailable";
      result.error = "failed to resolve configured repository path";
      return result;
    }
    result.repo_path = fs::path(absolute_repo);
    const std::string leaf =
        SanitizeComponent(config.machine_id + "-w" +
                          std::to_string(workspace_id));
    workspace_path = fs::path(absolute_root) /
                     SanitizeComponent(repo_name) / leaf;
  }
  if (require_directory) {
    const bool is_dir = fs::is_directory(workspace_path, ec);
    if (ec || !is_dir) {
      result.error_code = "workspace_not_ready";
      result.error = "workspace directory is not ready";
      return result;
    }
  }
  fs::path resolved_workspace;
  bool workspace_exists = false;
  if (!ResolveCanonicalOrWeak(workspace_path, &resolved_workspace,
                              &workspace_exists) ||
      (require_directory && !workspace_exists)) {
    result.error_code = "workspace_not_ready";
    result.error = "failed to resolve workspace directory";
    return result;
  }
  if (!IsPathWithin(canonical_root, resolved_workspace)) {
    result.error_code = "workspace_not_ready";
    result.error = "workspace path escapes the worktree root";
    return result;
  }
  result.path = std::move(resolved_workspace);
  result.ok = true;
  return result;
}

bool IsValidUtf8(std::string_view text) {
  std::size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) {
      ++i;
      continue;
    }
    std::size_t length = 0;
    if (c >= 0xC2 && c <= 0xDF) {
      length = 2;
    } else if (c >= 0xE0 && c <= 0xEF) {
      length = 3;
    } else if (c >= 0xF0 && c <= 0xF4) {
      length = 4;
    } else {
      return false;
    }
    if (i + length > text.size()) {
      return false;
    }
    for (std::size_t j = 1; j < length; ++j) {
      const unsigned char next = static_cast<unsigned char>(text[i + j]);
      if ((next & 0xC0) != 0x80) {
        return false;
      }
    }
    const unsigned char second = static_cast<unsigned char>(text[i + 1]);
    if ((c == 0xE0 && second < 0xA0) || (c == 0xED && second >= 0xA0) ||
        (c == 0xF0 && second < 0x90) || (c == 0xF4 && second >= 0x90)) {
      return false;
    }
    i += length;
  }
  return true;
}

bool ContainsNulByte(std::string_view text) {
  return text.find('\0') != std::string_view::npos;
}

std::string TrimWhitespace(std::string_view text) {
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

std::string SummarizeGitFailure(const OperationResult& result) {
  std::string detail = TrimWhitespace(result.stderr_text);
  if (detail.empty()) {
    detail = TrimWhitespace(result.stdout_text);
  }
  if (result.timed_out) {
    detail = detail.empty() ? "git command timed out"
                            : detail + " (git command timed out)";
  }
  if (detail.empty()) {
    detail = result.error;
  }
  if (detail.empty()) {
    detail = "exit_code=" + std::to_string(result.exit_code);
  }
  if (detail.size() > 400) {
    detail.resize(400);
  }
  return detail;
}

asio::awaitable<OperationResult> RunGit(ProcessExecutor* executor,
                                        const std::string& git_command,
                                        const fs::path& directory,
                                        std::vector<std::string> args,
                                        std::int64_t timeout_ms,
                                        std::size_t max_output_bytes,
                                        bool optional_locks) {
  Operation operation;
  operation.argv.push_back(git_command);
  operation.argv.push_back("-C");
  operation.argv.push_back(directory.string());
  for (std::string& arg : args) {
    operation.argv.push_back(std::move(arg));
  }
  operation.working_directory = directory.string();
  operation.env_overrides["GIT_TERMINAL_PROMPT"] = "0";
  if (optional_locks) {
    operation.env_overrides["GIT_OPTIONAL_LOCKS"] = "0";
  }
  operation.timeout_ms = timeout_ms;
  operation.max_output_bytes = max_output_bytes;
  auto control = std::make_shared<OperationControl>();
  co_return co_await executor->Run(std::move(operation), std::move(control));
}

protocol::WorkspaceGitStatusEntry ParseStatusEntry(std::string_view record) {
  protocol::WorkspaceGitStatusEntry entry;
  if (record.size() < 4 || record[2] != ' ') {
    return entry;
  }
  const char index = record[0];
  const char worktree = record[1];
  entry.path = std::string(record.substr(3));
  if (index != ' ') {
    entry.index_status = std::string(1, index);
  }
  if (worktree != ' ') {
    entry.worktree_status = std::string(1, worktree);
  }
  if (index == '?' && worktree == '?') {
    entry.state = "untracked";
    entry.untracked = true;
  } else if (index == 'U' || worktree == 'U' ||
             (index == 'A' && worktree == 'A') ||
             (index == 'D' && worktree == 'D')) {
    entry.state = "conflicted";
  } else if (index == 'R') {
    entry.state = "renamed";
  } else if (index == 'C') {
    entry.state = "copied";
  } else if (index == 'A') {
    entry.state = "added";
  } else if (index == 'D' || worktree == 'D') {
    entry.state = "deleted";
  } else if (index == 'M' || worktree == 'M') {
    entry.state = "modified";
  } else if (index == 'T' || worktree == 'T') {
    entry.state = "typechange";
  } else {
    entry.state = "modified";
  }
  return entry;
}

void ParsePorcelainStatus(std::string_view output,
                          std::vector<protocol::WorkspaceGitStatusEntry>* entries) {
  std::size_t pos = 0;
  while (pos < output.size()) {
    const std::size_t end = output.find('\0', pos);
    if (end == std::string_view::npos) {
      break;
    }
    const std::string_view record = output.substr(pos, end - pos);
    pos = end + 1;
    protocol::WorkspaceGitStatusEntry entry = ParseStatusEntry(record);
    if (entry.path.empty()) {
      continue;
    }
    const char index = record[0];
    if (index == 'R' || index == 'C') {
      const std::size_t original_end = output.find('\0', pos);
      if (original_end == std::string_view::npos) {
        break;
      }
      entry.original_path =
          std::string(output.substr(pos, original_end - pos));
      pos = original_end + 1;
    }
    entries->push_back(std::move(entry));
  }
}

protocol::WorkspaceGitStatusResult MakeGitError(std::int64_t workspace_id,
                                                std::string_view path,
                                                std::string message) {
  protocol::WorkspaceGitStatusResult result;
  result.ok = false;
  result.code = "git_error";
  result.message = std::move(message);
  result.workspace_id = workspace_id;
  result.path = std::string(path);
  result.clean = false;
  return result;
}

struct ListedEntry {
  std::string name;
  std::string relative;
  std::string type;
  std::int64_t size = 0;
  bool symlink = false;
  fs::path path;
};

void CollectChildren(const fs::path& directory,
                     const fs::path& workspace_root,
                     std::string_view relative_dir,
                     std::vector<ListedEntry>* children) {
  std::error_code ec;
  fs::directory_iterator iterator(directory, ec);
  if (ec) {
    return;
  }
  for (const fs::directory_entry& entry : iterator) {
    const fs::path child_path = entry.path();
    const std::string name = child_path.filename().string();
    if (name.empty() || name == ".git") {
      continue;
    }
    ListedEntry listed;
    listed.name = name;
    listed.relative = relative_dir.empty()
                          ? name
                          : std::string(relative_dir) + "/" + name;
    listed.path = child_path;
    std::error_code status_ec;
    listed.symlink = IsReparseOrSymlink(child_path);
    fs::path target = child_path;
    if (listed.symlink) {
      fs::path resolved;
      bool exists = false;
      if (!ResolveCanonicalOrWeak(child_path, &resolved, &exists) ||
          !IsPathWithin(workspace_root, resolved) ||
          HasGitMetadataComponent(workspace_root, resolved)) {
        continue;
      }
      if (!exists) {
        continue;
      }
      target = resolved;
    }
    const fs::file_status target_status = fs::status(target, status_ec);
    if (status_ec) {
      continue;
    }
    if (target_status.type() == fs::file_type::directory) {
      listed.type = "directory";
    } else if (target_status.type() == fs::file_type::regular) {
      listed.type = "file";
      const std::uintmax_t size = fs::file_size(target, status_ec);
      if (!status_ec) {
        listed.size = static_cast<std::int64_t>(size);
      }
    } else {
      continue;
    }
    children->push_back(std::move(listed));
  }
  std::sort(children->begin(), children->end(),
            [](const ListedEntry& left, const ListedEntry& right) {
              const bool left_dir = left.type == "directory";
              const bool right_dir = right.type == "directory";
              if (left_dir != right_dir) {
                return left_dir;
              }
              std::string left_fold = left.name;
              std::string right_fold = right.name;
              std::transform(left_fold.begin(), left_fold.end(),
                             left_fold.begin(), [](unsigned char c) {
                               return static_cast<char>(std::tolower(c));
                             });
              std::transform(right_fold.begin(), right_fold.end(),
                             right_fold.begin(), [](unsigned char c) {
                               return static_cast<char>(std::tolower(c));
                             });
              if (left_fold != right_fold) {
                return left_fold < right_fold;
              }
              return left.name < right.name;
            });
}

void TraverseTree(const fs::path& directory, const fs::path& workspace_root,
                  std::string_view relative_dir, int depth_remaining,
                  std::size_t* total_path_bytes,
                  protocol::WorkspaceListResult* result) {
  if (depth_remaining < 1 || result->truncated) {
    return;
  }
  std::vector<ListedEntry> children;
  CollectChildren(directory, workspace_root, relative_dir, &children);
  for (const ListedEntry& child : children) {
    const std::size_t entry_bytes =
        child.relative.size() + child.name.size();
    if (static_cast<int>(result->entries.size()) >= result->entry_limit ||
        *total_path_bytes + entry_bytes >
            protocol::kMaxWorkspaceTreePathBytes) {
      result->truncated = true;
      return;
    }
    *total_path_bytes += entry_bytes;
    protocol::WorkspaceEntry entry;
    entry.path = child.relative;
    entry.name = child.name;
    entry.type = child.type;
    entry.size = child.size;
    entry.symlink = child.symlink;
    result->entries.push_back(std::move(entry));
    if (child.type == "directory" && !child.symlink &&
        depth_remaining > 1) {
      TraverseTree(child.path, workspace_root, child.relative,
                   depth_remaining - 1, total_path_bytes, result);
      if (result->truncated) {
        return;
      }
    }
  }
}

}  // namespace

ResolvedWorkspace ResolveWorkspacePath(const WorkerConfig& config,
                                       std::int64_t workspace_id,
                                       std::string_view workspace_kind,
                                       std::string_view repo) {
  return ResolveWorkspaceInternal(config, workspace_id, workspace_kind, repo,
                                  true);
}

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
    const fs::path path =
        fs::path(absolute_root) / "scratch" /
        ("w" + std::to_string(spec.workspace_id));
    std::error_code ec;
    if (fs::exists(path, ec)) {
      if (!fs::is_directory(path, ec)) {
        result.error_code = "workspace_not_ready";
        result.error = "scratch workspace path exists and is not a directory";
        co_return result;
      }
      const bool empty = fs::is_empty(path, ec);
      if (ec || !empty) {
        result.error_code = "workspace_not_ready";
        result.error = "scratch workspace path is not empty";
        co_return result;
      }
    } else {
      fs::create_directories(path, ec);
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
  const std::string branch =
      spec.branch.empty() ? "agent/" + leaf : spec.branch;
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

protocol::WorkspaceListResult ListWorkspaceFiles(
    const WorkerConfig& config, const protocol::WorkspaceListRequest& request) {
  protocol::WorkspaceListResult result;
  result.workspace_id = request.workspace_id;
  result.path = request.path;
  result.depth = std::clamp(request.depth, 1,
                            protocol::kMaxWorkspaceTreeDepth);
  result.entry_limit = std::clamp(request.limit, 1,
                                  protocol::kMaxWorkspaceTreeEntries);
  auto workspace = ResolveWorkspaceInternal(
      config, request.workspace_id, request.workspace_kind, request.repo,
      true);
  if (!workspace.ok) {
    result.ok = false;
    result.code = workspace.error_code;
    result.message = workspace.error;
    return result;
  }
  auto safe = ValidateWorkspacePath(workspace.path, request.path, true, true);
  if (!safe.ok) {
    result.ok = false;
    result.code = safe.code;
    result.message = safe.message;
    return result;
  }
  std::error_code ec;
  if (!fs::is_directory(safe.resolved, ec)) {
    result.ok = false;
    result.code = "invalid_request";
    result.message = "path is not a directory";
    return result;
  }
  result.path = safe.relative;
  std::size_t total_path_bytes = 0;
  TraverseTree(safe.resolved, workspace.path, safe.relative, result.depth,
               &total_path_bytes, &result);
  return result;
}

protocol::WorkspaceReadResult ReadWorkspaceFile(
    const WorkerConfig& config, const protocol::WorkspaceReadRequest& request) {
  const std::int64_t max_bytes =
      static_cast<std::int64_t>(protocol::kMaxWorkspaceFileBytes);
  protocol::WorkspaceReadResult result;
  result.workspace_id = request.workspace_id;
  result.path = request.path;
  result.max_bytes = max_bytes;
  auto workspace = ResolveWorkspaceInternal(
      config, request.workspace_id, request.workspace_kind, request.repo,
      true);
  if (!workspace.ok) {
    result.ok = false;
    result.code = workspace.error_code;
    result.message = workspace.error;
    return result;
  }
  auto safe = ValidateWorkspacePath(workspace.path, request.path, false, true);
  if (!safe.ok) {
    result.ok = false;
    result.code = safe.code;
    result.message = safe.message;
    return result;
  }
  result.path = safe.relative;
  std::error_code ec;
  if (!fs::is_regular_file(safe.resolved, ec)) {
    result.ok = false;
    result.code = "invalid_request";
    result.message = "path is not a regular file";
    return result;
  }
  const std::uintmax_t size_value = fs::file_size(safe.resolved, ec);
  if (ec) {
    result.ok = false;
    result.code = "invalid_request";
    result.message = "failed to stat file";
    return result;
  }
  const std::int64_t size = static_cast<std::int64_t>(size_value);
  result.size = size;
  if (size > max_bytes) {
    result.ok = false;
    result.code = "file_too_large";
    result.message = "file size " + std::to_string(size) +
                     " exceeds maximum read size " +
                     std::to_string(max_bytes) + " bytes";
    result.too_large = true;
    return result;
  }
  std::ifstream file(safe.resolved, std::ios::binary);
  if (!file) {
    result.ok = false;
    result.code = "invalid_request";
    result.message = "failed to open file";
    return result;
  }
  std::string bytes(static_cast<std::size_t>(size), '\0');
  if (size > 0) {
    file.read(bytes.data(), static_cast<std::streamsize>(size));
    const std::streamsize read = file.gcount();
    if (read < 0 || static_cast<std::int64_t>(read) != size) {
      result.ok = false;
      result.code = "invalid_request";
      result.message = "failed to read file";
      return result;
    }
  }
  if (ContainsNulByte(bytes) || !IsValidUtf8(bytes)) {
    result.ok = false;
    result.code = "binary_file";
    result.message = "binary file (" + std::to_string(size) +
                     " bytes) cannot be displayed as text";
    result.binary = true;
    result.encoding = "binary";
    return result;
  }
  result.ok = true;
  result.content = std::move(bytes);
  if (result.content.size() >= 3 &&
      static_cast<unsigned char>(result.content[0]) == 0xEF &&
      static_cast<unsigned char>(result.content[1]) == 0xBB &&
      static_cast<unsigned char>(result.content[2]) == 0xBF) {
    result.encoding = "utf-8-bom";
  } else {
    result.encoding = "utf-8";
  }
  return result;
}

asio::awaitable<protocol::WorkspaceGitStatusResult> ReadWorkspaceGitStatus(
    ProcessExecutor* executor, const WorkerConfig& config,
    const protocol::WorkspaceGitStatusRequest& request) {
  protocol::WorkspaceGitStatusResult result;
  result.workspace_id = request.workspace_id;
  result.path = request.path;
  if (executor == nullptr) {
    co_return MakeGitError(request.workspace_id, request.path,
                           "git executor is unavailable");
  }
  auto workspace = ResolveWorkspaceInternal(
      config, request.workspace_id, request.workspace_kind, request.repo,
      true);
  if (!workspace.ok) {
    protocol::WorkspaceGitStatusResult failure;
    failure.ok = false;
    failure.code = workspace.error_code;
    failure.message = workspace.error;
    failure.workspace_id = request.workspace_id;
    failure.path = request.path;
    co_return failure;
  }
  if (request.workspace_kind != "git") {
    co_return MakeGitError(
        request.workspace_id, request.path,
        "scratch workspace is not a Git workspace; git status is unavailable");
  }
  auto safe = ValidateWorkspacePath(workspace.path, request.path, true, false);
  if (!safe.ok) {
    protocol::WorkspaceGitStatusResult failure;
    failure.ok = false;
    failure.code = safe.code;
    failure.message = safe.message;
    failure.workspace_id = request.workspace_id;
    failure.path = request.path;
    co_return failure;
  }
  result.path = safe.relative;
  std::vector<std::string> args = {
      "status", "--porcelain=v1", "-z", "--untracked-files=all"};
  if (!safe.relative.empty()) {
    args.push_back("--");
    args.push_back(safe.relative);
  }
  auto git = co_await RunGit(executor, config.git_command, workspace.path,
                             std::move(args), kGitStatusTimeoutMs,
                             protocol::kMaxWorkspaceGitOutputBytes, true);
  if (!git.launched || git.timed_out || git.cancelled ||
      git.exit_code != 0 || !git.error_code.empty()) {
    co_return MakeGitError(request.workspace_id, request.path,
                           "git status failed: " +
                               SummarizeGitFailure(git));
  }
  ParsePorcelainStatus(git.stdout_text, &result.entries);
  result.truncated = git.stdout_truncated;
  result.clean = result.entries.empty();
  co_return result;
}

asio::awaitable<protocol::WorkspaceGitDiffResult> ReadWorkspaceGitDiff(
    ProcessExecutor* executor, const WorkerConfig& config,
    const protocol::WorkspaceGitDiffRequest& request) {
  protocol::WorkspaceGitDiffResult result;
  result.workspace_id = request.workspace_id;
  result.path = request.path;
  result.max_bytes =
      static_cast<std::int64_t>(protocol::kMaxWorkspaceGitOutputBytes);
  if (executor == nullptr) {
    result.ok = false;
    result.code = "git_error";
    result.message = "git executor is unavailable";
    co_return result;
  }
  auto workspace = ResolveWorkspaceInternal(
      config, request.workspace_id, request.workspace_kind, request.repo,
      true);
  if (!workspace.ok) {
    result.ok = false;
    result.code = workspace.error_code;
    result.message = workspace.error;
    co_return result;
  }
  if (request.workspace_kind != "git") {
    result.ok = false;
    result.code = "git_error";
    result.message =
        "scratch workspace is not a Git workspace; git diff is unavailable";
    co_return result;
  }
  auto safe = ValidateWorkspacePath(workspace.path, request.path, true, false);
  if (!safe.ok) {
    result.ok = false;
    result.code = safe.code;
    result.message = safe.message;
    co_return result;
  }
  result.path = safe.relative;

  // Diff semantics: tracked staged and unstaged changes against HEAD. Untracked
  // files are reported separately from workspace-relative git status and are
  // never folded into the unified diff text.
  protocol::WorkspaceGitStatusRequest status_request;
  status_request.workspace_id = request.workspace_id;
  status_request.workspace_kind = request.workspace_kind;
  status_request.repo = request.repo;
  status_request.path = safe.relative;
  auto status =
      co_await ReadWorkspaceGitStatus(executor, config, status_request);
  if (!status.ok) {
    result.ok = false;
    result.code = status.code;
    result.message = status.message;
    co_return result;
  }
  for (const protocol::WorkspaceGitStatusEntry& entry : status.entries) {
    if (entry.untracked) {
      result.untracked.push_back(entry.path);
    }
  }
  std::vector<std::string> args = {
      "diff",     "--no-ext-diff", "--no-color", "--no-textconv",
      "--unified=3", "HEAD"};
  if (!safe.relative.empty()) {
    args.push_back("--");
    args.push_back(safe.relative);
  }
  auto git = co_await RunGit(executor, config.git_command, workspace.path,
                             std::move(args), kGitDiffTimeoutMs,
                             protocol::kMaxWorkspaceGitOutputBytes, true);
  if (!git.launched || git.timed_out || git.cancelled ||
      git.exit_code != 0 || !git.error_code.empty()) {
    result.ok = false;
    result.code = "git_error";
    result.message =
        "git diff failed: " + SummarizeGitFailure(git);
    co_return result;
  }
  result.diff = std::move(git.stdout_text);
  result.truncated = git.stdout_truncated || status.truncated;
  result.has_changes = !result.diff.empty() || !status.entries.empty();
  co_return result;
}

asio::awaitable<protocol::WorkspaceRemoveResult> RemoveWorkspace(
    ProcessExecutor* executor, const WorkerConfig& config,
    const protocol::WorkspaceRemoveRequest& request) {
  protocol::WorkspaceRemoveResult result;
  result.workspace_id = request.workspace_id;
  result.workspace_kind = request.workspace_kind;
  if (executor == nullptr) {
    result.ok = false;
    result.code = "workspace_not_ready";
    result.message = "workspace executor is unavailable";
    co_return result;
  }
  auto workspace = ResolveWorkspaceInternal(
      config, request.workspace_id, request.workspace_kind, request.repo,
      true);
  if (!workspace.ok) {
    result.ok = false;
    result.code = workspace.error_code;
    result.message = workspace.error;
    co_return result;
  }
  if (request.workspace_kind == "scratch") {
    std::error_code ec;
    if (!RemovePathSafely(workspace.path) ||
        fs::exists(workspace.path, ec)) {
      result.ok = false;
      result.code = "workspace_not_ready";
      result.message = "failed to remove scratch workspace";
      co_return result;
    }
    result.ok = true;
    co_return result;
  }
  if (request.workspace_kind != "git") {
    result.ok = false;
    result.code = "invalid_request";
    result.message = "unsupported workspace kind";
    co_return result;
  }
  std::vector<std::string> status_args = {
      "status", "--porcelain=v1", "-z", "--untracked-files=all"};
  auto status = co_await RunGit(executor, config.git_command, workspace.path,
                                std::move(status_args), kGitStatusTimeoutMs,
                                protocol::kMaxWorkspaceGitOutputBytes, true);
  if (!status.launched || status.timed_out || status.cancelled ||
      status.exit_code != 0 || !status.error_code.empty()) {
    result.ok = false;
    result.code = "git_error";
    result.message =
        "git status failed before removal: " + SummarizeGitFailure(status);
    co_return result;
  }
  if (!status.stdout_text.empty() || status.stdout_truncated) {
    result.ok = false;
    result.code = "workspace_busy";
    result.message =
        "workspace has uncommitted changes and cannot be removed";
    co_return result;
  }
  std::vector<std::string> remove_args = {"worktree", "remove",
                                          workspace.path.string()};
  auto removed = co_await RunGit(executor, config.git_command,
                                 workspace.repo_path,
                                 std::move(remove_args),
                                 kGitRemoveTimeoutMs,
                                 protocol::kMaxWorkspaceGitOutputBytes,
                                 false);
  if (!removed.launched || removed.timed_out || removed.cancelled ||
      removed.exit_code != 0 || !removed.error_code.empty()) {
    result.ok = false;
    result.code = "git_error";
    result.message =
        "git worktree remove failed: " + SummarizeGitFailure(removed);
    co_return result;
  }
  std::error_code ec;
  if (fs::exists(workspace.path, ec)) {
    if (!RemovePathSafely(workspace.path) ||
        fs::exists(workspace.path, ec)) {
      result.ok = false;
      result.code = "git_error";
      result.message =
          "worktree directory still exists after removal";
      co_return result;
    }
  }
  result.ok = true;
  co_return result;
}

}  // namespace agent_hub::worker
