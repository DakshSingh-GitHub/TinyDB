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

} // namespace tinydb::crypto
