#include "hub/git_hooks.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>

#include <boost/json.hpp>

#include "common/strings.h"
#include "common/time.h"
#include "protocol/messages.h"

namespace agent_hub::hub {
namespace {

constexpr char kHookMarker[] = "# managed by agent-hub";
constexpr std::uint64_t kMaxReadBytesPerPoll = 64 * 1024;
std::string ResolveExecutablePath(const std::string& argv0) {
  std::error_code ec;
  std::filesystem::path path(argv0);
  if (path.is_absolute()) {
    return path.lexically_normal().generic_string();
  }
  if (path.has_parent_path()) {
    auto absolute = std::filesystem::absolute(path, ec);
    if (!ec) {
      return absolute.lexically_normal().generic_string();
    }
  }
  if (!argv0.empty() && argv0.find('/') == std::string::npos &&
      argv0.find('\\') == std::string::npos) {
    const char* path_env = std::getenv("PATH");
    if (path_env != nullptr) {
      const std::string search(path_env);
#ifdef _WIN32
      constexpr char kPathSeparator = ';';
#else
      constexpr char kPathSeparator = ':';
#endif
      std::size_t start = 0;
      while (start <= search.size()) {
        const std::size_t end = search.find(kPathSeparator, start);
        const std::string dir =
            search.substr(start, end == std::string::npos ? end : end - start);
        if (!dir.empty()) {
          std::filesystem::path candidate =
              std::filesystem::path(dir) / path.filename();
          if (std::filesystem::exists(candidate, ec)) {
            auto absolute = std::filesystem::absolute(candidate, ec);
            if (!ec) {
              return absolute.lexically_normal().generic_string();
            }
          }
        }
        if (end == std::string::npos) {
          break;
        }
        start = end + 1;
      }
    }
  }
  auto absolute = std::filesystem::absolute(path, ec);
  if (!ec) {
    return absolute.lexically_normal().generic_string();
  }
  return argv0;
}

std::string BuildHookScript(const GitRepoConfig& repo,
                            const std::vector<std::string>& protected_branches,
                            const std::string& hub_executable,
                            const std::string& audit_path) {
  std::string script;
  script += "#!/bin/sh\n";
  script += kHookMarker;
  script += ": pre-receive hook for repository ";
  script += repo.name;
  script += "\n";
  script += "set -u\n";
  script += "hub_exe=" + common::SingleQuoteShell(hub_executable) + "\n";
  script += "audit_file=" + common::SingleQuoteShell(audit_path) + "\n";
  script += "repo_name=" + common::SingleQuoteShell(repo.name) + "\n";
  script += "record() {\n";
  script += "  \"$hub_exe\" --git-hook-record \"$audit_file\" \"$repo_name\" "
            "\"$1\" \"$2\" \"$3\" \"$4\" \"$5\" 2>/dev/null || true\n";
  script += "}\n";
  script += "zero=0000000000000000000000000000000000000000\n";
  script += "status=0\n";
  script += "while read -r old new ref; do\n";
  script += "  [ -n \"$ref\" ] || continue\n";
  script += "  reason=\"\"\n";
  if (!protected_branches.empty()) {
    script += "  for protected in";
    for (const std::string& branch : protected_branches) {
      script += " " + common::SingleQuoteShell(branch);
    }
    script += "; do\n";
    script += "    if [ \"$ref\" = \"refs/heads/$protected\" ]; then\n";
    script += "      reason=\"protected_branch\"\n";
    script += "    fi\n";
    script += "  done\n";
  }
  script += "  if [ -z \"$reason\" ]; then\n";
  script += "    case \"$ref\" in\n";
  script += "      refs/heads/agent/*) ;;\n";
  script += "      *) reason=\"branch_convention\" ;;\n";
  script += "    esac\n";
  script += "  fi\n";
  script += "  if [ -z \"$reason\" ]; then\n";
  script += "    branch=$(printf '%s' \"$ref\" | "
            "sed 's#^refs/heads/agent/##')\n";
  script += "    machine=$(printf '%s' \"$branch\" | "
            "sed 's/-[^-]*$//')\n";
  script += "    task=$(printf '%s' \"$branch\" | sed 's/.*-//')\n";
  script += "    case \"$machine\" in\n";
  script += "      \"\"|.*|*[!A-Za-z0-9._-]*) "
            "reason=\"branch_convention\" ;;\n";
  script += "    esac\n";
  script += "    case \"$task\" in\n";
  script += "      w*)\n";
  script += "        digits=${task#w}\n";
  script += "        case \"$digits\" in\n";
  script += "          \"\"|*[!0-9]*) reason=\"branch_convention\" ;;\n";
  script += "        esac ;;\n";
  script += "      \"\"|*[!0-9]*) reason=\"branch_convention\" ;;\n";
  script += "    esac\n";
  script += "  fi\n";
  script += "  if [ -z \"$reason\" ] && [ \"$new\" = \"$zero\" ]; then\n";
  script += "    reason=\"non_fast_forward\"\n";
  script += "  fi\n";
  script += "  if [ -z \"$reason\" ] && [ \"$old\" != \"$zero\" ]; then\n";
  script += "    if ! git merge-base --is-ancestor \"$old\" \"$new\" "
            ">/dev/null 2>&1; then\n";
  script += "      reason=\"non_fast_forward\"\n";
  script += "    fi\n";
  script += "  fi\n";
  script += "  if [ -n \"$reason\" ]; then\n";
  script += "    record \"$ref\" \"$old\" \"$new\" \"rejected\" \"$reason\"\n";
  script += "    printf 'agent-hub: rejected %s (%s)\\n' \"$ref\" "
            "\"$reason\" >&2\n";
  script += "    status=1\n";
  script += "  else\n";
  script += "    record \"$ref\" \"$old\" \"$new\" \"accepted\" \"\"\n";
  script += "  fi\n";
  script += "done\n";
  script += "exit \"$status\"\n";
  return script;
}

bool GetStringField(const boost::json::object& object,
                    std::string_view key, std::string* out) {
  const boost::json::value* value = object.if_contains(key);
  if (value == nullptr || !value->is_string()) {
    return false;
  }
  *out = std::string(value->as_string());
  return true;
}

bool IsDigits(std::string_view text) {
  return !text.empty() &&
         std::all_of(text.begin(), text.end(),
                     [](char c) { return c >= '0' && c <= '9'; });
}

}  // namespace
std::string GitHookAuditPath(const std::string& repo_path) {
  return (std::filesystem::path(repo_path) / "agent-hub-hook-events.jsonl")
      .string();
}

namespace {

bool AppendGitHookRecord(const std::string& audit_path,
                         const std::string& repo, const std::string& ref,
                         const std::string& old_commit,
                         const std::string& new_commit,
                         const std::string& outcome,
                         const std::string& reason) {
  boost::json::object object;
  object["repo"] = repo;
  object["ref"] = ref;
  object["old_commit"] = old_commit;
  object["new_commit"] = new_commit;
  object["outcome"] = outcome;
  object["reason"] = reason;
  object["recorded_at_ms"] = common::NowMillis();
  const std::string line = protocol::SerializeJson(object);
  std::ofstream out(audit_path, std::ios::binary | std::ios::app);
  if (!out) {
    return false;
  }
  out << line << "\n";
  out.flush();
  return out.good();
}

}  // namespace

int RunGitHookRecord(int argc, char** argv) {
  if (argc != 9) {
    std::fprintf(stderr,
                 "usage: agent_hubd --git-hook-record AUDIT_FILE REPO REF "
                 "OLD NEW OUTCOME REASON\n");
    return 2;
  }
  if (!AppendGitHookRecord(argv[2], argv[3], argv[4], argv[5], argv[6],
                           argv[7], argv[8])) {
    std::fprintf(stderr,
                 "agent-hub: failed to append git hook audit record\n");
    return 1;
  }
  return 0;
}

bool InstallGitHooks(const HubConfig& config, const std::string& argv0,
                     std::string* error) {
  if (config.git_repos.empty()) {
    return true;
  }
  const std::string hub_executable = ResolveExecutablePath(argv0);
  for (const GitRepoConfig& repo : config.git_repos) {
    std::error_code ec;
    const std::filesystem::path repo_path(repo.path);
    if (!std::filesystem::is_directory(repo_path, ec) ||
        !std::filesystem::exists(repo_path / "HEAD", ec) ||
        !std::filesystem::is_directory(repo_path / "objects", ec)) {
      if (error != nullptr) {
        *error = "git repo '" + repo.name + "' is not a bare repository: " +
                 repo.path;
      }
      return false;
    }
    const std::filesystem::path hooks_dir = repo_path / "hooks";
    std::filesystem::create_directories(hooks_dir, ec);
    if (ec) {
      if (error != nullptr) {
        *error = "failed to create hooks directory for git repo '" +
                 repo.name + "': " + ec.message();
      }
      return false;
    }
    const std::string audit_path = GitHookAuditPath(repo.path);
    {
      std::ofstream audit(audit_path, std::ios::binary | std::ios::app);
      if (!audit) {
        if (error != nullptr) {
          *error = "failed to open git hook audit file: " + audit_path;
        }
        return false;
      }
    }
    const std::filesystem::path hook_path = hooks_dir / "pre-receive";
    if (std::filesystem::exists(hook_path, ec)) {
      std::ifstream existing(hook_path, std::ios::binary);
      const std::string contents((std::istreambuf_iterator<char>(existing)),
                                 std::istreambuf_iterator<char>());
      if (contents.find(kHookMarker) == std::string::npos) {
        if (error != nullptr) {
          *error = "refusing to overwrite unmanaged pre-receive hook: " +
                   hook_path.string();
        }
        return false;
      }
    }
    const std::string script =
        BuildHookScript(repo, config.protected_branches, hub_executable,
                        audit_path);
    {
      std::ofstream out(hook_path, std::ios::binary | std::ios::trunc);
      if (!out) {
        if (error != nullptr) {
          *error = "failed to write git hook: " + hook_path.string();
        }
        return false;
      }
      out << script;
      out.flush();
      if (!out) {
        if (error != nullptr) {
          *error = "failed to write git hook: " + hook_path.string();
        }
        return false;
      }
    }
    std::filesystem::permissions(
        hook_path,
        std::filesystem::perms::owner_all |
            std::filesystem::perms::group_read |
            std::filesystem::perms::group_exec |
            std::filesystem::perms::others_read |
            std::filesystem::perms::others_exec,
        ec);
#ifndef _WIN32
    if (ec) {
      if (error != nullptr) {
        *error = "failed to mark git hook executable: " + hook_path.string();
      }
      return false;
    }
#endif
  }
  return true;
}

bool ReadGitHookAuditLines(const std::string& audit_path,
                           std::uint64_t* offset,
                           std::vector<std::string>* lines) {
  std::ifstream in(audit_path, std::ios::binary);
  if (!in) {
    return true;
  }
  in.seekg(0, std::ios::end);
  const std::streamoff end = in.tellg();
  if (end <= 0 || static_cast<std::uint64_t>(end) <= *offset) {
    return true;
  }
  in.seekg(static_cast<std::streamoff>(*offset), std::ios::beg);
  if (!in) {
    *offset = 0;
    return false;
  }
  const std::uint64_t available = static_cast<std::uint64_t>(end) - *offset;
  const std::size_t to_read = static_cast<std::size_t>(
      std::min<std::uint64_t>(available, kMaxReadBytesPerPoll));
  std::string data(to_read, '\0');
  in.read(data.data(), static_cast<std::streamsize>(to_read));
  const std::streamsize got = in.gcount();
  if (got <= 0) {
    return true;
  }
  data.resize(static_cast<std::size_t>(got));
  std::size_t start = 0;
  std::uint64_t consumed = 0;
  for (;;) {
    const std::size_t newline = data.find('\n', start);
    if (newline == std::string::npos) {
      break;
    }
    lines->push_back(data.substr(start, newline - start));
    consumed += newline - start + 1;
    start = newline + 1;
  }
  *offset += consumed;
  return true;
}

bool ParseGitHookAuditLine(const std::string& repo_name,
                           const std::string& line,
                           GitHookAuditRecord* record) {
  auto parsed = protocol::ParseJson(line);
  if (!parsed.ok()) {
    return false;
  }
  boost::json::value value = std::move(parsed).TakeValue();
  if (!value.is_object()) {
    return false;
  }
  const boost::json::object& object = value.as_object();
  std::string repo;
  std::string ref;
  std::string old_commit;
  std::string new_commit;
  std::string outcome;
  std::string reason;
  if (!GetStringField(object, "ref", &ref) ||
      !GetStringField(object, "old_commit", &old_commit) ||
      !GetStringField(object, "new_commit", &new_commit) ||
      !GetStringField(object, "outcome", &outcome) ||
      !GetStringField(object, "reason", &reason)) {
    return false;
  }
  if (object.if_contains("repo") != nullptr) {
    GetStringField(object, "repo", &repo);
  }
  if (repo.empty()) {
    repo = repo_name;
  }
  if (outcome != "accepted" && outcome != "rejected") {
    return false;
  }
  record->event_type =
      outcome == "accepted" ? "git_push_accepted" : "git_push_rejected";
  boost::json::object payload;
  payload["repo"] = repo;
  payload["ref"] = ref;
  std::string branch = ref;
  constexpr std::string_view kHeadsPrefix = "refs/heads/";
  if (branch.starts_with(kHeadsPrefix)) {
    branch = branch.substr(kHeadsPrefix.size());
  }
  payload["branch"] = branch;
  payload["old_commit"] = old_commit;
  payload["new_commit"] = new_commit;
  payload["outcome"] = outcome;
  payload["reason"] = reason;
  const boost::json::value* recorded = object.if_contains("recorded_at_ms");
  if (recorded != nullptr && recorded->is_int64()) {
    payload["recorded_at_ms"] = recorded->get_int64();
  }
  constexpr std::string_view kAgentPrefix = "agent/";
  if (branch.starts_with(kAgentPrefix)) {
    const std::string_view rest =
        std::string_view(branch).substr(kAgentPrefix.size());
    const std::size_t dash = rest.rfind('-');
    if (dash != std::string_view::npos && dash > 0 &&
        dash + 1 < rest.size()) {
      const std::string_view machine = rest.substr(0, dash);
      const std::string_view task_text = rest.substr(dash + 1);
      if (common::IsValidMachineId(machine) && IsDigits(task_text)) {
        std::int64_t task_id = 0;
        const auto [ptr, ec] = std::from_chars(
            task_text.data(), task_text.data() + task_text.size(), task_id);
        if (ec == std::errc() &&
            ptr == task_text.data() + task_text.size() && task_id > 0) {
          payload["machine_id"] = std::string(machine);
          payload["task_id"] = task_id;
        }
      }
    }
  }
  record->payload = std::move(payload);
  return true;
}

}  // namespace agent_hub::hub
