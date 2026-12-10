#include <gtest/gtest.h>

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

} // namespace
} // namespace tinydb
