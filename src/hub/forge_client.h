#ifndef AGENT_HUB_SRC_HUB_FORGE_CLIENT_H_
#define AGENT_HUB_SRC_HUB_FORGE_CLIENT_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <boost/asio/io_context.hpp>

#include "common/result.h"
#include "hub/config.h"

namespace agent_hub::hub {

struct ForgePullRequest {
  std::int64_t number = 0;
  std::string url;
  std::string state;
  std::string title;
  std::string head_branch;
  std::string base_branch;
};

struct ForgePullRequestCreate {
  std::string title;
  std::string body;
  std::string head;
  std::string base;
};

using ForgePullRequestCompletion =
    std::function<void(common::Result<ForgePullRequest>)>;

// Validates forge CLI configuration. An all-empty config is valid (forge
// integration disabled). Otherwise URL, token and at least one repo mapping
// are required.
bool ValidateForgeConfig(const ForgeConfig& config, std::string* error);

// Minimal Gitea/Forgejo-compatible API client for pull requests. All network
// work runs on the hub io_context and completes on that executor. Tokens are
// sent only in the authorization header and never logged.
class ForgeClient {
 public:
  ForgeClient(boost::asio::io_context& io, ForgeConfig config);
  ~ForgeClient();

  ForgeClient(const ForgeClient&) = delete;
  ForgeClient& operator=(const ForgeClient&) = delete;

  void CreatePullRequest(std::string owner_repo,
                         ForgePullRequestCreate request,
                         ForgePullRequestCompletion complete);
  void GetPullRequest(std::string owner_repo, std::int64_t number,
                      ForgePullRequestCompletion complete);

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace agent_hub::hub

#endif  // AGENT_HUB_SRC_HUB_FORGE_CLIENT_H_
