#include "common/crypto.h"

#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <cstddef>
#include <string>
#include <vector>

namespace agent_hub::common {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

}  // namespace

Sha256Digest Sha256Digest::Compute(std::string_view data) {
  Sha256Digest digest;
  SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(),
         digest.bytes_.data());
  return digest;
}

std::string Sha256Digest::ToHex() const {
  std::string out(bytes_.size() * 2, '\0');
  for (std::size_t i = 0; i < bytes_.size(); ++i) {
    out[i * 2] = kHexDigits[bytes_[i] >> 4];
    out[i * 2 + 1] = kHexDigits[bytes_[i] & 0x0f];
  }
  return out;
}

bool Sha256Digest::ConstantTimeEquals(const Sha256Digest& other) const {
  return CRYPTO_memcmp(bytes_.data(), other.bytes_.data(), bytes_.size()) == 0;
}

std::string RandomHex(std::size_t byte_count) {
  std::vector<unsigned char> bytes(byte_count);
  if (byte_count == 0 ||
      RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
    return {};
  }
  std::string out(bytes.size() * 2, '\0');
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    out[i * 2] = kHexDigits[bytes[i] >> 4];
    out[i * 2 + 1] = kHexDigits[bytes[i] & 0x0f];
  }
  return out;
}

}  // namespace agent_hub::common
