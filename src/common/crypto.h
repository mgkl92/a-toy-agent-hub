#ifndef AGENT_HUB_SRC_COMMON_CRYPTO_H_
#define AGENT_HUB_SRC_COMMON_CRYPTO_H_

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace agent_hub::common {

// A SHA-256 digest stored as raw bytes so callers cannot confuse it with
// arbitrary text. Constant-time comparison is exposed on the type itself.
class Sha256Digest {
 public:
  static constexpr std::size_t kSize = 32;

  Sha256Digest() = default;

  // Returns the SHA-256 digest of `data`.
  static Sha256Digest Compute(std::string_view data);

  // Returns the lowercase hex encoding of the digest.
  std::string ToHex() const;

  // Compares two digests without leaking prefix match timing.
  bool ConstantTimeEquals(const Sha256Digest& other) const;

 private:
  std::array<unsigned char, kSize> bytes_{};
};

// Returns `byte_count` cryptographically random bytes as lowercase hex.
// Returns an empty string if the random source fails.
std::string RandomHex(std::size_t byte_count);

}  // namespace agent_hub::common

#endif  // AGENT_HUB_SRC_COMMON_CRYPTO_H_
