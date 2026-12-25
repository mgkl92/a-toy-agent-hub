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
inline constexpr std::int64_t kMaxAlertThresholdMs = kMaxLedgerTtlMs;
inline constexpr std::int64_t kDefaultSessionStuckMs = 5 * 60 * 1000;
inline constexpr std::int64_t kDefaultHeartbeatLostMs = 15000;
inline constexpr std::int64_t kDefaultTokenBudgetTokens = 1000000;
inline constexpr std::int64_t kMaxTokenBudgetTokens = 1000000000000LL;
inline constexpr std::int64_t kDefaultEventRetentionMs =
    7LL * 24 * 60 * 60 * 1000;
inline constexpr std::int64_t kMaxEventRetentionMs =
    365LL * 24 * 60 * 60 * 1000;
inline constexpr std::int64_t kDefaultMessageRetentionMs =
    7LL * 24 * 60 * 60 * 1000;
inline constexpr std::int64_t kMaxMessageRetentionMs =
    365LL * 24 * 60 * 60 * 1000;
inline constexpr std::int64_t kDefaultAlertRetentionMs =
    7LL * 24 * 60 * 60 * 1000;
inline constexpr std::int64_t kMaxAlertRetentionMs =
    365LL * 24 * 60 * 60 * 1000;
inline constexpr std::int64_t kDefaultSessionItemRetentionMs =
    30LL * 24 * 60 * 60 * 1000;
inline constexpr std::int64_t kMaxSessionItemRetentionMs =
    365LL * 24 * 60 * 60 * 1000;
static_assert(kDefaultGateTtlMs == 300000,
              "--gate-ttl-ms usage text must match kDefaultGateTtlMs");
static_assert(kDefaultSessionStuckMs == 300000,
              "--session-stuck-ms usage text must match default");
static_assert(kDefaultHeartbeatLostMs == 15000,
              "--heartbeat-lost-ms usage text must match default");
static_assert(kDefaultTokenBudgetTokens == 1000000,
              "--token-budget-tokens usage text must match default");
static_assert(kDefaultEventRetentionMs == 604800000,
              "--event-retention-ms usage text must match default");
static_assert(kDefaultMessageRetentionMs == 604800000,
              "--message-retention-ms usage text must match default");
static_assert(kDefaultAlertRetentionMs == 604800000,
              "--alert-retention-ms usage text must match default");
static_assert(kMaxAlertRetentionMs == 31536000000,
              "--alert-retention-ms usage text must match max");
static_assert(kDefaultSessionItemRetentionMs == 2592000000,
              "--session-item-retention-ms usage text must match default");
static_assert(kMaxSessionItemRetentionMs == 31536000000,
              "--session-item-retention-ms usage text must match max");

struct WorkerCredential {
  std::string machine_id;
  common::Sha256Digest token_hash;
};

struct GitRepoConfig {
  std::string name;
  std::string path;
};

struct ForgeRepoConfig {
  std::string name;
  std::string owner_repo;
};

struct ForgeConfig {
  std::string url;
  std::string token;
  std::vector<ForgeRepoConfig> repos;

  bool Enabled() const { return !url.empty(); }
};

struct HubConfig {
  std::string bind_address = "127.0.0.1";
  std::uint16_t port = 8787;
  std::string db_path = "agent_hub.sqlite3";
  std::string tls_cert_path;
  std::string tls_key_path;
  std::int64_t gate_ttl_ms = kDefaultGateTtlMs;
  std::int64_t session_stuck_ms = kDefaultSessionStuckMs;
  std::int64_t heartbeat_lost_ms = kDefaultHeartbeatLostMs;
  std::int64_t token_budget_tokens = kDefaultTokenBudgetTokens;
  std::int64_t event_retention_ms = kDefaultEventRetentionMs;
  std::int64_t message_retention_ms = kDefaultMessageRetentionMs;
  std::int64_t alert_retention_ms = kDefaultAlertRetentionMs;
  std::int64_t session_item_retention_ms = kDefaultSessionItemRetentionMs;
  common::Sha256Digest operator_token_hash;
  std::vector<WorkerCredential> worker_credentials;
  std::vector<GitRepoConfig> git_repos;
  std::vector<std::string> protected_branches = {"main", "master"};
  ForgeConfig forge;
};

}  // namespace agent_hub::hub

#endif  // AGENT_HUB_SRC_HUB_CONFIG_H_
