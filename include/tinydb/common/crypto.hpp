#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tinydb/common/status.hpp"

namespace tinydb::crypto {

inline constexpr std::size_t kSha256DigestSize = 32;
inline constexpr std::size_t kSha256BlockSize = 64;
inline constexpr std::size_t kPbkdf2SaltSize = 16;
inline constexpr uint32_t kPbkdf2Iterations = 100000;

using Sha256Digest = std::array<uint8_t, kSha256DigestSize>;

[[nodiscard]] Sha256Digest sha256(std::span<const uint8_t> data) noexcept;
[[nodiscard]] Sha256Digest sha256(std::string_view data) noexcept;

[[nodiscard]] Sha256Digest hmac_sha256(std::span<const uint8_t> key,
                                       std::span<const uint8_t> data) noexcept;
[[nodiscard]] Sha256Digest hmac_sha256(std::string_view key, std::string_view data) noexcept;

[[nodiscard]] std::vector<uint8_t> pbkdf2_hmac_sha256(std::string_view password,
                                                      std::span<const uint8_t> salt,
                                                      uint32_t iterations = kPbkdf2Iterations,
                                                      std::size_t dk_len = kSha256DigestSize);

[[nodiscard]] Result<std::vector<uint8_t>> random_bytes(std::size_t count);

[[nodiscard]] bool constant_time_equals(std::span<const uint8_t> a,
                                        std::span<const uint8_t> b) noexcept;

[[nodiscard]] std::string hex_encode(std::span<const uint8_t> bytes);
[[nodiscard]] Result<std::vector<uint8_t>> hex_decode(std::string_view hex);

// Produces portable format: pbkdf2_sha256$100000$<hex_salt>$<hex_dk>
[[nodiscard]] Result<std::string> hash_password(std::string_view password);

// Verifies plaintext password against portable pbkdf2_sha256$<iter>$<salt>$<dk> hash.
[[nodiscard]] bool verify_password(std::string_view password, std::string_view stored_hash);

// AES-256-GCM (FIPS-197 + NIST SP 800-38D), zero external dependencies.
inline constexpr std::size_t kAes256KeySize = 32;
inline constexpr std::size_t kGcmNonceSize  = 12;
inline constexpr std::size_t kGcmTagSize    = 16;

using Aes256Key = std::array<uint8_t, kAes256KeySize>;
using GcmNonce  = std::array<uint8_t, kGcmNonceSize>;
using GcmTag    = std::array<uint8_t, kGcmTagSize>;

// Encrypts plaintext into ciphertext (ciphertext.size() == plaintext.size(); in-place allowed).
// Writes 16-byte authentication tag into out_tag.
void aes256_gcm_encrypt(const Aes256Key& key,
                        const GcmNonce& nonce,
                        std::span<const uint8_t> aad,
                        std::span<const uint8_t> plaintext,
                        std::span<uint8_t> ciphertext,
                        GcmTag& out_tag) noexcept;

// Decrypts ciphertext into plaintext (in-place allowed) and verifies expected_tag in constant time.
// Returns false (and zeroes plaintext buffer) if authentication fails.
[[nodiscard]] bool aes256_gcm_decrypt(const Aes256Key& key,
                                      const GcmNonce& nonce,
                                      std::span<const uint8_t> aad,
                                      std::span<const uint8_t> ciphertext,
                                      const GcmTag& expected_tag,
                                      std::span<uint8_t> plaintext) noexcept;

} // namespace tinydb::crypto
