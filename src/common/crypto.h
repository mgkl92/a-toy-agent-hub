#ifndef AGENT_HUB_SRC_COMMON_CRYPTO_H_
#define AGENT_HUB_SRC_COMMON_CRYPTO_H_

#include <cstddef>
#include <string>
#include <string_view>

namespace agent_hub::common {

// Returns the lowercase hex SHA-256 digest of `data`.
std::string Sha256Hex(std::string_view data);

// Returns `byte_count` cryptographically random bytes as lowercase hex.
// Returns an empty string if the random source fails.
std::string RandomHex(std::size_t byte_count);

// Compares two strings without leaking prefix match timing.
bool ConstantTimeEquals(std::string_view a, std::string_view b);

}  // namespace agent_hub::common

#endif  // AGENT_HUB_SRC_COMMON_CRYPTO_H_
