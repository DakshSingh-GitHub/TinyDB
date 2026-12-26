#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>

#include <gtest/gtest.h>

#include "tinydb/storage/disk_manager.hpp"

using namespace tinydb;
using namespace tinydb::storage;

namespace {

std::filesystem::path temp_db_path(const std::string& name)
{
    auto p = std::filesystem::temp_directory_path() / ("tinydb_dm_" + name + ".db");
    std::filesystem::remove(p);
    std::filesystem::remove(std::filesystem::path(p.string() + ".wal"));
    return p;
}

} // namespace

TEST(DiskManager, MmapReadPathMatchesPreadAndCoheresWithWrites)
{
    const auto path = temp_db_path("mmap_read_coherence");
    constexpr PageID kNumPages = 500;

    // 1. Write 500 plaintext pages via standard pread/pwrite handle.
    {
        auto dm = DiskManager::open(path);
        ASSERT_TRUE(dm.has_value());
        for (PageID p = 0; p < kNumPages; ++p) {
            PageID alloc = INVALID_PAGE_ID;
            auto ar = (*dm)->allocate_page();
            ASSERT_TRUE(ar.has_value());
            alloc = *ar;
            ASSERT_EQ(alloc, p);

            std::array<std::byte, PAGE_SIZE> buf{};
            std::memset(buf.data(), static_cast<int>(p & 0xFFU), PAGE_SIZE);
            std::memcpy(buf.data(), &p, sizeof(p));
            ASSERT_TRUE((*dm)->write_page(p, buf).has_value());
        }
        ASSERT_TRUE((*dm)->sync().has_value());
    }

    // 2. Reopen with 64 MiB mmap window, verify reads match and stay coherent with pwrite overwrites.
    {
        auto dm = DiskManager::open(path, /*read_only=*/false, /*encryption_key=*/{},
                                    /*mmap_size_bytes=*/64ULL * 1024ULL * 1024ULL);
        ASSERT_TRUE(dm.has_value());
        EXPECT_EQ((*dm)->mapped_bytes(), static_cast<std::size_t>(kNumPages) * PAGE_SIZE);

        std::array<std::byte, PAGE_SIZE> read_buf{};
        for (PageID p = 0; p < kNumPages; ++p) {
            ASSERT_TRUE((*dm)->read_page(p, read_buf).has_value());
            PageID got_pid = 0;
            std::memcpy(&got_pid, read_buf.data(), sizeof(got_pid));
            EXPECT_EQ(got_pid, p);
            EXPECT_EQ(static_cast<uint8_t>(read_buf[100]), static_cast<uint8_t>(p & 0xFFU));
        }

        // Overwrite a page via pwrite() and verify MAP_SHARED mmap immediately sees updated bytes.
        std::array<std::byte, PAGE_SIZE> updated{};
        std::memset(updated.data(), 0xA5, PAGE_SIZE);
        const PageID target = 42;
        ASSERT_TRUE((*dm)->write_page(target, updated).has_value());
        ASSERT_TRUE((*dm)->read_page(target, read_buf).has_value());
        EXPECT_EQ(std::memcmp(read_buf.data(), updated.data(), PAGE_SIZE), 0);

        (*dm)->close();
        EXPECT_EQ((*dm)->mapped_bytes(), 0U);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));

    // 3. Encrypted DB must never map plaintext pages even when mmap_size_bytes > 0.
    const auto enc_path = temp_db_path("mmap_encrypted_fallback");
    {
        auto dm = DiskManager::open(enc_path, /*read_only=*/false, "mmap-test-secret",
                                    /*mmap_size_bytes=*/64ULL * 1024ULL * 1024ULL);
        ASSERT_TRUE(dm.has_value());
        EXPECT_EQ((*dm)->mapped_bytes(), 0U);
        auto p = (*dm)->allocate_page();
        ASSERT_TRUE(p.has_value());
        std::array<std::byte, PAGE_SIZE> data{};
        std::memset(data.data(), 0x3C, PAGE_SIZE);
        ASSERT_TRUE((*dm)->write_page(*p, data).has_value());
    }
    {
        auto dm = DiskManager::open(enc_path, /*read_only=*/false, "mmap-test-secret",
                                    /*mmap_size_bytes=*/64ULL * 1024ULL * 1024ULL);
        ASSERT_TRUE(dm.has_value());
        EXPECT_EQ((*dm)->mapped_bytes(), 0U);
        std::array<std::byte, PAGE_SIZE> read_buf{};
        ASSERT_TRUE((*dm)->read_page(0, read_buf).has_value());
        EXPECT_EQ(static_cast<uint8_t>(read_buf[0]), 0x3CU);
    }

    std::filesystem::remove(enc_path);
    std::filesystem::remove(std::filesystem::path(enc_path.string() + ".wal"));
}
