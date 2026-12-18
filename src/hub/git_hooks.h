#ifndef AGENT_HUB_SRC_HUB_GIT_HOOKS_H_
#define AGENT_HUB_SRC_HUB_GIT_HOOKS_H_

#include <cstdint>
#include <string>
#include <vector>

#include <boost/json/object.hpp>

#include "hub/config.h"

namespace agent_hub::hub {

struct GitHookAuditRecord {
  std::string event_type;
  boost::json::object payload;
};

// Handles the internal --git-hook-record mode invoked by installed hooks to
// append a JSON audit line. Returns the process exit code.
int RunGitHookRecord(int argc, char** argv);

// Installs the managed pre-receive hook into every configured bare repo.
bool InstallGitHooks(const HubConfig& config, const std::string& argv0,
                     std::string* error);

// Reads complete lines appended after *offset, advancing *offset only over
// complete newline-terminated records.
bool ReadGitHookAuditLines(const std::string& audit_path,
                           std::uint64_t* offset,
                           std::vector<std::string>* lines);

// Parses one audit line into an event type and payload for the ledger.
bool ParseGitHookAuditLine(const std::string& repo_name,
                           const std::string& line,
                           GitHookAuditRecord* record);

std::string GitHookAuditPath(const std::string& repo_path);

}  // namespace agent_hub::hub

#endif  // AGENT_HUB_SRC_HUB_GIT_HOOKS_H_
