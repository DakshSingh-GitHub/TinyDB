#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#include "tinydb/common/auth.hpp"
#include "tinydb/common/crypto.hpp"

namespace tinydb {
namespace {

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::string& name)
        : path_(std::filesystem::temp_directory_path() / name)
    {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

TEST(CryptoAuthTest, Sha256AndHmacKnownVectors)
{
    const auto digest = crypto::sha256("abc");
    EXPECT_EQ(crypto::hex_encode(digest),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    const auto mac = crypto::hmac_sha256("Jefe", "what do ya want for nothing?");
    EXPECT_EQ(crypto::hex_encode(mac),
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
}

TEST(CryptoAuthTest, Pbkdf2HashingVerificationAndSaltUniqueness)
{
    auto h1 = crypto::hash_password("s3cr3t!");
    auto h2 = crypto::hash_password("s3cr3t!");
    ASSERT_TRUE(h1.has_value());
    ASSERT_TRUE(h2.has_value());

    EXPECT_EQ(h1->rfind("pbkdf2_sha256$100000$", 0), 0u);
    EXPECT_NE(*h1, *h2);

    EXPECT_TRUE(crypto::verify_password("s3cr3t!", *h1));
    EXPECT_TRUE(crypto::verify_password("s3cr3t!", *h2));
    EXPECT_FALSE(crypto::verify_password("wrong_password", *h1));
    EXPECT_FALSE(crypto::verify_password("", *h1));
    EXPECT_FALSE(crypto::verify_password("s3cr3t!", "invalid$format"));
}

TEST(CryptoAuthTest, ConstantTimeEquals)
{
    const std::array<uint8_t, 4> a{1, 2, 3, 4};
    const std::array<uint8_t, 4> b{1, 2, 3, 4};
    const std::array<uint8_t, 4> c{1, 2, 3, 5};
    const std::array<uint8_t, 3> d{1, 2, 3};

    EXPECT_TRUE(crypto::constant_time_equals(a, b));
    EXPECT_FALSE(crypto::constant_time_equals(a, c));
    EXPECT_FALSE(crypto::constant_time_equals(a, d));
}

TEST(CryptoAuthTest, MasterUserCreationPersistenceAndPermissions)
{
    ScopedTempDir auth_dir("tinydb_auth_unit_test");
    const std::string dir_str = auth_dir.path().string();
    ::setenv("TINYDB_AUTH_DIR", dir_str.c_str(), 1);

    EXPECT_FALSE(auth::master_user_exists());

    auto create_res = auth::create_master_user("masterpass123");
    ASSERT_TRUE(create_res.has_value()) << create_res.error().message;
    EXPECT_TRUE(auth::master_user_exists());

#if !defined(_WIN32)
    struct stat dir_st {};
    ASSERT_EQ(::stat(auth_dir.path().c_str(), &dir_st), 0);
    EXPECT_EQ(dir_st.st_mode & 0777, 0700);

    struct stat file_st {};
    ASSERT_EQ(::stat(auth::master_auth_path().c_str(), &file_st), 0);
    EXPECT_EQ(file_st.st_mode & 0777, 0600);
#endif

    auto ok = auth::verify_master_user("tdb", "masterpass123");
    ASSERT_TRUE(ok.has_value());
    EXPECT_TRUE(*ok);

    auto bad_pw = auth::verify_master_user("tdb", "wrong");
    ASSERT_TRUE(bad_pw.has_value());
    EXPECT_FALSE(*bad_pw);

    auto bad_user = auth::verify_master_user("other", "masterpass123");
    ASSERT_TRUE(bad_user.has_value());
    EXPECT_FALSE(*bad_user);

    // Upsert global parent-tier viewer and editor
    ASSERT_TRUE(auth::upsert_parent_user("global_viewer", "gvpass", UserRole::Viewer).has_value());
    ASSERT_TRUE(auth::upsert_parent_user("global_editor", "gepass", UserRole::Editor).has_value());
    EXPECT_FALSE(auth::upsert_parent_user("tdb", "hacked", UserRole::Viewer).has_value());

    auto gv = auth::authenticate_parent_user("global_viewer", "gvpass");
    ASSERT_TRUE(gv.has_value() && gv->has_value());
    EXPECT_EQ((*gv)->role, UserRole::Viewer);
    EXPECT_TRUE((*gv)->allowed_tables.empty());

    auto ge = auth::authenticate_parent_user("global_editor", "gepass");
    ASSERT_TRUE(ge.has_value() && ge->has_value());
    EXPECT_EQ((*ge)->role, UserRole::Editor);
    EXPECT_TRUE((*ge)->allowed_tables.empty());

    // Master tdb still authenticates after adding parent users
    auto tdb_still_ok = auth::verify_master_user("tdb", "masterpass123");
    ASSERT_TRUE(tdb_still_ok.has_value());
    EXPECT_TRUE(*tdb_still_ok);

    ::unsetenv("TINYDB_AUTH_DIR");
}

TEST(CryptoAuthTest, Aes256GcmNistSp80038dTestCases13To16AndTamperDetection)
{
    auto from_hex = [](std::string_view s) {
        auto r = crypto::hex_decode(s);
        EXPECT_TRUE(r.has_value()) << "Bad hex: " << s;
        return r.value_or(std::vector<uint8_t>{});
    };

    auto run_kat = [&](std::string_view key_hex, std::string_view iv_hex,
                       std::string_view pt_hex, std::string_view aad_hex,
                       std::string_view ct_hex, std::string_view tag_hex) {
        const auto kv = from_hex(key_hex);
        const auto ivv = from_hex(iv_hex);
        const auto pt = from_hex(pt_hex);
        const auto aad = from_hex(aad_hex);
        const auto expected_ct = from_hex(ct_hex);
        const auto expected_tag = from_hex(tag_hex);

        crypto::Aes256Key key{};
        crypto::GcmNonce nonce{};
        std::copy(kv.begin(), kv.end(), key.begin());
        std::copy(ivv.begin(), ivv.end(), nonce.begin());

        std::vector<uint8_t> ct(pt.size());
        crypto::GcmTag tag{};
        crypto::aes256_gcm_encrypt(key, nonce, aad, pt, ct, tag);
        EXPECT_EQ(crypto::hex_encode(ct), crypto::hex_encode(expected_ct));
        EXPECT_EQ(crypto::hex_encode(tag), crypto::hex_encode(expected_tag));

        std::vector<uint8_t> dec(ct.size());
        EXPECT_TRUE(crypto::aes256_gcm_decrypt(key, nonce, aad, ct, tag, dec));
        EXPECT_EQ(dec, pt);
    };

    // NIST SP 800-38D Test Case 13 (zero key, zero IV, empty PT, empty AAD)
    run_kat("0000000000000000000000000000000000000000000000000000000000000000",
            "000000000000000000000000",
            "",
            "",
            "",
            "530f8afbc74536b9a963b4f1c4cb738b");

    // Test Case 14 (zero key, zero IV, 16-byte zero PT, empty AAD)
    run_kat("0000000000000000000000000000000000000000000000000000000000000000",
            "000000000000000000000000",
            "00000000000000000000000000000000",
            "",
            "cea7403d4d606b6e074ec5d3baf39d18",
            "d0d1c8a799996bf0265b98b5d48ab919");

    // Test Case 15 (64-byte PT, empty AAD)
    run_kat("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308",
            "cafebabefacedbaddecaf888",
            "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
            "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b391aafd255",
            "",
            "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
            "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662898015ad",
            "b094dac5d93471bdec1a502270e3cc6c");

    // Test Case 16 (60-byte PT, 20-byte AAD)
    run_kat("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308",
            "cafebabefacedbaddecaf888",
            "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
            "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39",
            "feedfacedeadbeeffeedfacedeadbeefabaddad2",
            "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
            "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662",
            "76fc6ece0f4e1768cddf8853bb2d551b");

    // Edge cases: GMAC (empty PT, non-empty AAD), odd lengths (1, 15, 17, 4096), tamper checks.
    const auto kv = from_hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    crypto::Aes256Key key{};
    std::copy(kv.begin(), kv.end(), key.begin());
    const crypto::GcmNonce nonce{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    const std::array<uint8_t, 5> aad{'T', 'I', 'N', 'Y', '1'};

    // GMAC
    {
        crypto::GcmTag tag{};
        crypto::aes256_gcm_encrypt(key, nonce, aad, {}, {}, tag);
        EXPECT_TRUE(crypto::aes256_gcm_decrypt(key, nonce, aad, {}, tag, {}));
        auto bad_aad = aad;
        bad_aad[0] ^= 1;
        EXPECT_FALSE(crypto::aes256_gcm_decrypt(key, nonce, bad_aad, {}, tag, {}));
    }

    for (std::size_t len : {std::size_t{1}, std::size_t{15}, std::size_t{17}, std::size_t{4096}}) {
        std::vector<uint8_t> pt(len);
        for (std::size_t i = 0; i < len; ++i) {
            pt[i] = static_cast<uint8_t>((i * 37 + 13) & 0xffu);
        }
        std::vector<uint8_t> ct(len);
        crypto::GcmTag tag{};
        crypto::aes256_gcm_encrypt(key, nonce, aad, pt, ct, tag);

        std::vector<uint8_t> dec(len, 0xaa);
        EXPECT_TRUE(crypto::aes256_gcm_decrypt(key, nonce, aad, ct, tag, dec));
        EXPECT_EQ(dec, pt);

        // Single-bit flip in ciphertext must fail and zero plaintext buffer.
        auto bad_ct = ct;
        bad_ct[len / 2] ^= 0x01;
        std::fill(dec.begin(), dec.end(), 0xaa);
        EXPECT_FALSE(crypto::aes256_gcm_decrypt(key, nonce, aad, bad_ct, tag, dec));
        EXPECT_TRUE(std::all_of(dec.begin(), dec.end(), [](uint8_t b) { return b == 0; }));

        // Single-bit flip in tag must fail.
        auto bad_tag = tag;
        bad_tag[15] ^= 0x80;
        EXPECT_FALSE(crypto::aes256_gcm_decrypt(key, nonce, aad, ct, bad_tag, dec));

        // Single-bit flip in nonce must fail.
        auto bad_nonce = nonce;
        bad_nonce[0] ^= 0x04;
        EXPECT_FALSE(crypto::aes256_gcm_decrypt(key, bad_nonce, aad, ct, tag, dec));

        // Single-bit flip in AAD must fail.
        auto bad_aad = aad;
        bad_aad[4] ^= 0x02;
        EXPECT_FALSE(crypto::aes256_gcm_decrypt(key, nonce, bad_aad, ct, tag, dec));
    }
}

} // namespace
} // namespace tinydb
