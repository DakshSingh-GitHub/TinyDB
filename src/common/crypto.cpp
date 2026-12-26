#include "tinydb/common/crypto.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <fstream>
#include <limits>

#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#endif

namespace tinydb::crypto {
namespace {

constexpr std::array<uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u,
};

constexpr std::array<uint32_t, 8> kSha256InitState = {
    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};

[[nodiscard]] constexpr uint32_t rotr(uint32_t x, uint32_t n) noexcept
{
    return (x >> n) | (x << (32u - n));
}

struct Sha256Context {
    std::array<uint32_t, 8> state{kSha256InitState};
    std::array<uint8_t, kSha256BlockSize> buffer{};
    std::size_t buffer_len{0};
    uint64_t total_bytes{0};

    void compress(const uint8_t* block) noexcept
    {
        std::array<uint32_t, 64> w{};
        for (std::size_t i = 0; i < 16; ++i) {
            const std::size_t idx = i * 4;
            w[i] = (static_cast<uint32_t>(block[idx]) << 24) |
                   (static_cast<uint32_t>(block[idx + 1]) << 16) |
                   (static_cast<uint32_t>(block[idx + 2]) << 8) |
                   static_cast<uint32_t>(block[idx + 3]);
        }
        for (std::size_t i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = state[0];
        uint32_t b = state[1];
        uint32_t c = state[2];
        uint32_t d = state[3];
        uint32_t e = state[4];
        uint32_t f = state[5];
        uint32_t g = state[6];
        uint32_t h = state[7];

        for (std::size_t i = 0; i < 64; ++i) {
            const uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = h + s1 + ch + kSha256K[i] + w[i];
            const uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = s0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }

    void update(std::span<const uint8_t> data) noexcept
    {
        if (data.empty()) {
            return;
        }
        total_bytes += static_cast<uint64_t>(data.size());
        std::size_t offset = 0;

        if (buffer_len > 0) {
            const std::size_t copy_len = std::min(kSha256BlockSize - buffer_len, data.size());
            std::memcpy(buffer.data() + buffer_len, data.data(), copy_len);
            buffer_len += copy_len;
            offset += copy_len;
            if (buffer_len == kSha256BlockSize) {
                compress(buffer.data());
                buffer_len = 0;
            }
        }

        while (offset + kSha256BlockSize <= data.size()) {
            compress(data.data() + offset);
            offset += kSha256BlockSize;
        }

        if (offset < data.size()) {
            const std::size_t rem = data.size() - offset;
            std::memcpy(buffer.data(), data.data() + offset, rem);
            buffer_len = rem;
        }
    }

    [[nodiscard]] Sha256Digest finalize() noexcept
    {
        const uint64_t bit_len = total_bytes * 8u;
        const uint8_t pad_one = 0x80u;
        update(std::span<const uint8_t>(&pad_one, 1));

        std::array<uint8_t, kSha256BlockSize> zeros{};
        if (buffer_len > 56) {
            const std::size_t pad_zeros = kSha256BlockSize - buffer_len;
            update(std::span<const uint8_t>(zeros.data(), pad_zeros));
        }
        if (buffer_len < 56) {
            const std::size_t pad_zeros = 56 - buffer_len;
            update(std::span<const uint8_t>(zeros.data(), pad_zeros));
        }

        std::array<uint8_t, 8> len_be{};
        for (std::size_t i = 0; i < 8; ++i) {
            len_be[i] = static_cast<uint8_t>((bit_len >> ((7u - i) * 8u)) & 0xffu);
        }
        std::memcpy(buffer.data() + 56, len_be.data(), 8);
        compress(buffer.data());

        Sha256Digest out{};
        for (std::size_t i = 0; i < 8; ++i) {
            out[i * 4] = static_cast<uint8_t>((state[i] >> 24) & 0xffu);
            out[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 16) & 0xffu);
            out[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 8) & 0xffu);
            out[i * 4 + 3] = static_cast<uint8_t>(state[i] & 0xffu);
        }
        return out;
    }
};

struct HmacSha256Prepared {
    Sha256Context ipad_ctx;
    Sha256Context opad_ctx;

    explicit HmacSha256Prepared(std::span<const uint8_t> key) noexcept
    {
        std::array<uint8_t, kSha256BlockSize> normalized_key{};
        if (key.size() > kSha256BlockSize) {
            const auto digest = sha256(key);
            std::memcpy(normalized_key.data(), digest.data(), digest.size());
        } else if (!key.empty()) {
            std::memcpy(normalized_key.data(), key.data(), key.size());
        }

        std::array<uint8_t, kSha256BlockSize> ipad{};
        std::array<uint8_t, kSha256BlockSize> opad{};
        for (std::size_t i = 0; i < kSha256BlockSize; ++i) {
            ipad[i] = static_cast<uint8_t>(normalized_key[i] ^ 0x36u);
            opad[i] = static_cast<uint8_t>(normalized_key[i] ^ 0x5cu);
        }
        ipad_ctx.update(ipad);
        opad_ctx.update(opad);
    }

    [[nodiscard]] Sha256Digest compute(std::span<const uint8_t> data) const noexcept
    {
        Sha256Context inner = ipad_ctx;
        inner.update(data);
        const Sha256Digest inner_hash = inner.finalize();

        Sha256Context outer = opad_ctx;
        outer.update(inner_hash);
        return outer.finalize();
    }
};

[[nodiscard]] int hex_nibble(char c) noexcept
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

} // namespace

Sha256Digest sha256(std::span<const uint8_t> data) noexcept
{
    Sha256Context ctx;
    ctx.update(data);
    return ctx.finalize();
}

Sha256Digest sha256(std::string_view data) noexcept
{
    return sha256(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data.data()),
                                           data.size()));
}

Sha256Digest hmac_sha256(std::span<const uint8_t> key, std::span<const uint8_t> data) noexcept
{
    const HmacSha256Prepared prepared(key);
    return prepared.compute(data);
}

Sha256Digest hmac_sha256(std::string_view key, std::string_view data) noexcept
{
    return hmac_sha256(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(key.data()), key.size()),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data.data()), data.size()));
}

std::vector<uint8_t> pbkdf2_hmac_sha256(std::string_view password, std::span<const uint8_t> salt,
                                        uint32_t iterations, std::size_t dk_len)
{
    std::vector<uint8_t> dk;
    if (dk_len == 0 || iterations == 0) {
        return dk;
    }
    dk.reserve(dk_len);

    const HmacSha256Prepared hmac(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(password.data()), password.size()));

    std::vector<uint8_t> salt_block(salt.size() + 4);
    if (!salt.empty()) {
        std::memcpy(salt_block.data(), salt.data(), salt.size());
    }

    const std::size_t num_blocks = (dk_len + kSha256DigestSize - 1) / kSha256DigestSize;
    for (std::size_t block_idx = 1; block_idx <= num_blocks; ++block_idx) {
        const uint32_t be_idx = static_cast<uint32_t>(block_idx);
        salt_block[salt.size()] = static_cast<uint8_t>((be_idx >> 24) & 0xffu);
        salt_block[salt.size() + 1] = static_cast<uint8_t>((be_idx >> 16) & 0xffu);
        salt_block[salt.size() + 2] = static_cast<uint8_t>((be_idx >> 8) & 0xffu);
        salt_block[salt.size() + 3] = static_cast<uint8_t>(be_idx & 0xffu);

        Sha256Digest u = hmac.compute(salt_block);
        Sha256Digest t = u;
        for (uint32_t iter = 2; iter <= iterations; ++iter) {
            u = hmac.compute(u);
            for (std::size_t j = 0; j < kSha256DigestSize; ++j) {
                t[j] = static_cast<uint8_t>(t[j] ^ u[j]);
            }
        }

        const std::size_t needed = std::min(kSha256DigestSize, dk_len - dk.size());
        dk.insert(dk.end(), t.begin(), t.begin() + static_cast<std::ptrdiff_t>(needed));
    }

    return dk;
}

Result<std::vector<uint8_t>> random_bytes(std::size_t count)
{
    std::vector<uint8_t> out(count);
    if (count == 0) {
        return out;
    }
#if defined(_WIN32)
    if (BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(count),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return make_error(ErrorCode::IOError, "BCryptGenRandom failed");
    }
    return out;
#else
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    if (!urandom) {
        return make_error(ErrorCode::IOError, "Failed to open /dev/urandom");
    }
    urandom.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(count));
    if (!urandom || static_cast<std::size_t>(urandom.gcount()) != count) {
        return make_error(ErrorCode::IOError, "Failed to read random bytes from /dev/urandom");
    }
    return out;
#endif
}

bool constant_time_equals(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    volatile uint8_t diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff = static_cast<uint8_t>(diff | static_cast<uint8_t>(a[i] ^ b[i]));
    }
    return diff == 0;
}

std::string hex_encode(std::span<const uint8_t> bytes)
{
    static constexpr char kHexDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t byte : bytes) {
        out.push_back(kHexDigits[(byte >> 4) & 0x0fu]);
        out.push_back(kHexDigits[byte & 0x0fu]);
    }
    return out;
}

Result<std::vector<uint8_t>> hex_decode(std::string_view hex)
{
    if ((hex.size() % 2) != 0) {
        return make_error(ErrorCode::InvalidArgument, "Invalid hex string length");
    }
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = hex_nibble(hex[i]);
        const int lo = hex_nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            return make_error(ErrorCode::InvalidArgument, "Invalid hex character");
        }
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

Result<std::string> hash_password(std::string_view password)
{
    if (password.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Password cannot be empty");
    }
    auto salt = random_bytes(kPbkdf2SaltSize);
    if (!salt) {
        return std::unexpected(salt.error());
    }
    const auto dk = pbkdf2_hmac_sha256(password, *salt, kPbkdf2Iterations, kSha256DigestSize);
    return "pbkdf2_sha256$" + std::to_string(kPbkdf2Iterations) + "$" + hex_encode(*salt) + "$" +
           hex_encode(dk);
}

bool verify_password(std::string_view password, std::string_view stored_hash)
{
    if (password.empty()) {
        return false;
    }
    const std::size_t p1 = stored_hash.find('$');
    if (p1 == std::string_view::npos) {
        return false;
    }
    const std::size_t p2 = stored_hash.find('$', p1 + 1);
    if (p2 == std::string_view::npos) {
        return false;
    }
    const std::size_t p3 = stored_hash.find('$', p2 + 1);
    if (p3 == std::string_view::npos) {
        return false;
    }
    if (stored_hash.find('$', p3 + 1) != std::string_view::npos) {
        return false;
    }

    const std::string_view algo = stored_hash.substr(0, p1);
    const std::string_view iter_sv = stored_hash.substr(p1 + 1, p2 - p1 - 1);
    const std::string_view salt_hex = stored_hash.substr(p2 + 1, p3 - p2 - 1);
    const std::string_view dk_hex = stored_hash.substr(p3 + 1);

    if (algo != "pbkdf2_sha256" || iter_sv.empty() || salt_hex.empty() || dk_hex.empty()) {
        return false;
    }

    uint32_t iterations = 0;
    const auto [ptr, ec] = std::from_chars(iter_sv.data(), iter_sv.data() + iter_sv.size(),
                                           iterations);
    constexpr uint32_t kMinPbkdf2Iterations = 1000;
    constexpr uint32_t kMaxPbkdf2Iterations = 2'000'000;
    if (ec != std::errc{} || ptr != iter_sv.data() + iter_sv.size() ||
        iterations < kMinPbkdf2Iterations || iterations > kMaxPbkdf2Iterations) {
        return false;
    }

    auto salt = hex_decode(salt_hex);
    auto expected_dk = hex_decode(dk_hex);
    if (!salt || !expected_dk || expected_dk->empty()) {
        return false;
    }

    const auto computed_dk = pbkdf2_hmac_sha256(password, *salt, iterations, expected_dk->size());
    return constant_time_equals(computed_dk, *expected_dk);
}

namespace {

constexpr std::array<uint8_t, 256> kAesSbox = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

constexpr std::array<uint8_t, 7> kAesRcon = {
    0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40,
};

using AesBlock = std::array<uint8_t, 16>;
using Aes256RoundKeys = std::array<uint8_t, 240>;

[[nodiscard]] constexpr uint8_t xtime(uint8_t a) noexcept
{
    return static_cast<uint8_t>((a << 1) ^ ((a & 0x80u) ? 0x1bu : 0x00u));
}

void aes256_expand_key(const Aes256Key& key, Aes256RoundKeys& rk) noexcept
{
    std::memcpy(rk.data(), key.data(), kAes256KeySize);
    std::array<uint8_t, 4> temp{};
    for (std::size_t i = 8; i < 60; ++i) {
        std::memcpy(temp.data(), rk.data() + (i - 1) * 4, 4);
        if (i % 8 == 0) {
            const uint8_t t = temp[0];
            temp[0] = static_cast<uint8_t>(kAesSbox[temp[1]] ^ kAesRcon[(i / 8) - 1]);
            temp[1] = kAesSbox[temp[2]];
            temp[2] = kAesSbox[temp[3]];
            temp[3] = kAesSbox[t];
        } else if (i % 8 == 4) {
            temp[0] = kAesSbox[temp[0]];
            temp[1] = kAesSbox[temp[1]];
            temp[2] = kAesSbox[temp[2]];
            temp[3] = kAesSbox[temp[3]];
        }
        const std::size_t dst = i * 4;
        const std::size_t prev = (i - 8) * 4;
        for (std::size_t j = 0; j < 4; ++j) {
            rk[dst + j] = static_cast<uint8_t>(rk[prev + j] ^ temp[j]);
        }
    }
}

void aes_add_round_key(AesBlock& s, const uint8_t* rk) noexcept
{
    for (std::size_t i = 0; i < 16; ++i) {
        s[i] = static_cast<uint8_t>(s[i] ^ rk[i]);
    }
}

void aes_sub_bytes(AesBlock& s) noexcept
{
    for (uint8_t& b : s) {
        b = kAesSbox[b];
    }
}

void aes_shift_rows(AesBlock& s) noexcept
{
    uint8_t t = s[1];
    s[1] = s[5];
    s[5] = s[9];
    s[9] = s[13];
    s[13] = t;

    std::swap(s[2], s[10]);
    std::swap(s[6], s[14]);

    t = s[15];
    s[15] = s[11];
    s[11] = s[7];
    s[7] = s[3];
    s[3] = t;
}

void aes_mix_columns(AesBlock& s) noexcept
{
    for (std::size_t c = 0; c < 4; ++c) {
        const std::size_t i = c * 4;
        const uint8_t a0 = s[i];
        const uint8_t a1 = s[i + 1];
        const uint8_t a2 = s[i + 2];
        const uint8_t a3 = s[i + 3];
        const uint8_t u = static_cast<uint8_t>(a0 ^ a1 ^ a2 ^ a3);
        s[i] = static_cast<uint8_t>(a0 ^ u ^ xtime(static_cast<uint8_t>(a0 ^ a1)));
        s[i + 1] = static_cast<uint8_t>(a1 ^ u ^ xtime(static_cast<uint8_t>(a1 ^ a2)));
        s[i + 2] = static_cast<uint8_t>(a2 ^ u ^ xtime(static_cast<uint8_t>(a2 ^ a3)));
        s[i + 3] = static_cast<uint8_t>(a3 ^ u ^ xtime(static_cast<uint8_t>(a3 ^ a0)));
    }
}

AesBlock aes256_encrypt_block(const Aes256RoundKeys& rk, const AesBlock& in) noexcept
{
    AesBlock s = in;
    aes_add_round_key(s, rk.data());
    for (std::size_t round = 1; round < 14; ++round) {
        aes_sub_bytes(s);
        aes_shift_rows(s);
        aes_mix_columns(s);
        aes_add_round_key(s, rk.data() + round * 16);
    }
    aes_sub_bytes(s);
    aes_shift_rows(s);
    aes_add_round_key(s, rk.data() + 14 * 16);
    return s;
}

void gcm_inc32(AesBlock& cb) noexcept
{
    uint32_t ctr = (static_cast<uint32_t>(cb[12]) << 24) |
                   (static_cast<uint32_t>(cb[13]) << 16) |
                   (static_cast<uint32_t>(cb[14]) << 8) |
                   static_cast<uint32_t>(cb[15]);
    ++ctr;
    cb[12] = static_cast<uint8_t>((ctr >> 24) & 0xffu);
    cb[13] = static_cast<uint8_t>((ctr >> 16) & 0xffu);
    cb[14] = static_cast<uint8_t>((ctr >> 8) & 0xffu);
    cb[15] = static_cast<uint8_t>(ctr & 0xffu);
}

// Multiplication in GF(2^128) per NIST SP 800-38D Algorithm 1.
AesBlock gf128_mul(const AesBlock& x, const AesBlock& y) noexcept
{
    AesBlock z{};
    AesBlock v = y;
    for (std::size_t i = 0; i < 128; ++i) {
        const bool bit_set = ((x[i >> 3] >> (7u - (i & 7u))) & 1u) != 0u;
        if (bit_set) {
            for (std::size_t j = 0; j < 16; ++j) {
                z[j] = static_cast<uint8_t>(z[j] ^ v[j]);
            }
        }
        const bool lsb = (v[15] & 1u) != 0u;
        for (std::size_t j = 15; j > 0; --j) {
            v[j] = static_cast<uint8_t>((v[j] >> 1) | ((v[j - 1] & 1u) << 7));
        }
        v[0] = static_cast<uint8_t>(v[0] >> 1);
        if (lsb) {
            v[0] = static_cast<uint8_t>(v[0] ^ 0xe1u);
        }
    }
    return z;
}

void ghash_update(const AesBlock& h, AesBlock& y, std::span<const uint8_t> data) noexcept
{
    std::size_t offset = 0;
    while (offset < data.size()) {
        const std::size_t chunk = std::min<std::size_t>(16, data.size() - offset);
        for (std::size_t j = 0; j < chunk; ++j) {
            y[j] = static_cast<uint8_t>(y[j] ^ data[offset + j]);
        }
        y = gf128_mul(y, h);
        offset += chunk;
    }
}

void write_u64_be(uint8_t* dst, uint64_t v) noexcept
{
    for (std::size_t i = 0; i < 8; ++i) {
        dst[i] = static_cast<uint8_t>((v >> ((7u - i) * 8u)) & 0xffu);
    }
}

GcmTag gcm_compute_tag(const Aes256RoundKeys& rk,
                       const AesBlock& h,
                       const AesBlock& j0,
                       std::span<const uint8_t> aad,
                       std::span<const uint8_t> ciphertext) noexcept
{
    AesBlock y{};
    ghash_update(h, y, aad);
    ghash_update(h, y, ciphertext);

    AesBlock len_block{};
    write_u64_be(len_block.data(), static_cast<uint64_t>(aad.size()) * 8u);
    write_u64_be(len_block.data() + 8, static_cast<uint64_t>(ciphertext.size()) * 8u);
    for (std::size_t j = 0; j < 16; ++j) {
        y[j] = static_cast<uint8_t>(y[j] ^ len_block[j]);
    }
    y = gf128_mul(y, h);

    const AesBlock s = aes256_encrypt_block(rk, j0);
    GcmTag tag{};
    for (std::size_t j = 0; j < 16; ++j) {
        tag[j] = static_cast<uint8_t>(y[j] ^ s[j]);
    }
    return tag;
}

void gcm_gctr(const Aes256RoundKeys& rk,
              const AesBlock& j0,
              std::span<const uint8_t> in,
              std::span<uint8_t> out) noexcept
{
    AesBlock cb = j0;
    std::size_t offset = 0;
    while (offset < in.size()) {
        gcm_inc32(cb);
        const AesBlock keystream = aes256_encrypt_block(rk, cb);
        const std::size_t chunk = std::min<std::size_t>(16, in.size() - offset);
        for (std::size_t j = 0; j < chunk; ++j) {
            out[offset + j] = static_cast<uint8_t>(in[offset + j] ^ keystream[j]);
        }
        offset += chunk;
    }
}

AesBlock make_j0(const GcmNonce& nonce) noexcept
{
    AesBlock j0{};
    std::memcpy(j0.data(), nonce.data(), kGcmNonceSize);
    j0[12] = 0x00;
    j0[13] = 0x00;
    j0[14] = 0x00;
    j0[15] = 0x01;
    return j0;
}

void secure_zero(std::span<uint8_t> buf) noexcept
{
    volatile uint8_t* p = buf.data();
    for (std::size_t i = 0; i < buf.size(); ++i) {
        p[i] = 0;
    }
}

void secure_zero_array(uint8_t* p, std::size_t n) noexcept
{
    volatile uint8_t* vp = p;
    for (std::size_t i = 0; i < n; ++i) {
        vp[i] = 0;
    }
}

} // namespace

void aes256_gcm_encrypt(const Aes256Key& key,
                        const GcmNonce& nonce,
                        std::span<const uint8_t> aad,
                        std::span<const uint8_t> plaintext,
                        std::span<uint8_t> ciphertext,
                        GcmTag& out_tag) noexcept
{
    Aes256RoundKeys rk{};
    aes256_expand_key(key, rk);
    const AesBlock zero{};
    const AesBlock h = aes256_encrypt_block(rk, zero);
    const AesBlock j0 = make_j0(nonce);

    const std::size_t len = plaintext.size();
    const auto ct_slice = ciphertext.subspan(0, len);
    gcm_gctr(rk, j0, plaintext, ct_slice);
    out_tag = gcm_compute_tag(rk, h, j0, aad, ct_slice);

    secure_zero_array(rk.data(), rk.size());
}

bool aes256_gcm_decrypt(const Aes256Key& key,
                        const GcmNonce& nonce,
                        std::span<const uint8_t> aad,
                        std::span<const uint8_t> ciphertext,
                        const GcmTag& expected_tag,
                        std::span<uint8_t> plaintext) noexcept
{
    Aes256RoundKeys rk{};
    aes256_expand_key(key, rk);
    const AesBlock zero{};
    const AesBlock h = aes256_encrypt_block(rk, zero);
    const AesBlock j0 = make_j0(nonce);

    const GcmTag computed_tag = gcm_compute_tag(rk, h, j0, aad, ciphertext);
    const bool ok = constant_time_equals(computed_tag, expected_tag);
    if (!ok) {
        secure_zero(plaintext.subspan(0, ciphertext.size()));
        secure_zero_array(rk.data(), rk.size());
        return false;
    }

    gcm_gctr(rk, j0, ciphertext, plaintext.subspan(0, ciphertext.size()));
    secure_zero_array(rk.data(), rk.size());
    return true;
}

} // namespace tinydb::crypto
