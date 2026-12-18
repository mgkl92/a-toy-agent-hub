#ifndef AGENT_HUB_SRC_HUB_CONFIG_H_
#define AGENT_HUB_SRC_HUB_CONFIG_H_

#include <cstdint>
#include <string>
#include <vector>

#include "common/crypto.h"

namespace agent_hub::hub {

inline constexpr std::int64_t kMaxLedgerTtlMs = 24LL * 60 * 60 * 1000;
inline constexpr std::int64_t kDefaultGateTtlMs = 5 * 60 * 1000;
inline constexpr std::int64_t kMaxGateTtlMs = kMaxLedgerTtlMs;
static_assert(kDefaultGateTtlMs == 300000,
              "--gate-ttl-ms usage text must match kDefaultGateTtlMs");

struct WorkerCredential {
  std::string machine_id;
  common::Sha256Digest token_hash;
};

struct GitRepoConfig {
  std::string name;
  std::string path;
};

struct HubConfig {
  std::string bind_address = "127.0.0.1";
  std::uint16_t port = 8787;
  std::string db_path = "agent_hub.sqlite3";
  std::string tls_cert_path;
  std::string tls_key_path;
  std::int64_t gate_ttl_ms = kDefaultGateTtlMs;
  common::Sha256Digest operator_token_hash;
  std::vector<WorkerCredential> worker_credentials;
  std::vector<GitRepoConfig> git_repos;
  std::vector<std::string> protected_branches = {"main", "master"};
};

}  // namespace agent_hub::hub

#endif  // AGENT_HUB_SRC_HUB_CONFIG_H_
