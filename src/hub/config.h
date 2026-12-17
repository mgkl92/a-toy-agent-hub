#ifndef AGENT_HUB_SRC_HUB_CONFIG_H_
#define AGENT_HUB_SRC_HUB_CONFIG_H_

#include <cstdint>
#include <string>
#include <vector>

#include "common/crypto.h"

namespace agent_hub::hub {

struct WorkerCredential {
  std::string machine_id;
  common::Sha256Digest token_hash;
};

struct HubConfig {
  std::string bind_address = "127.0.0.1";
  std::uint16_t port = 8787;
  std::string db_path = "agent_hub.sqlite3";
  std::string tls_cert_path;
  std::string tls_key_path;
  common::Sha256Digest operator_token_hash;
  std::vector<WorkerCredential> worker_credentials;
};

}  // namespace agent_hub::hub

#endif  // AGENT_HUB_SRC_HUB_CONFIG_H_
