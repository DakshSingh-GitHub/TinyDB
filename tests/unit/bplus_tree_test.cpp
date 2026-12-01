#include <algorithm>
#include <filesystem>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "tinydb/index/bplus_tree.hpp"
#include "tinydb/storage/buffer_pool.hpp"
#include "tinydb/storage/disk_manager.hpp"

using namespace tinydb;
using namespace tinydb::index;
using namespace tinydb::storage;

namespace {

std::filesystem::path temp_db_path(const std::string& name)
{
    auto p = std::filesystem::temp_directory_path() / ("tinydb_bpt_" + name + ".db");
    std::filesystem::remove(p);
    std::filesystem::remove(std::filesystem::path(p.string() + ".wal"));
    return p;
}

} // namespace

TEST(BPlusTree, SplitsMergesRedistributionAndRangeScanSmallOrder)
{
    const auto path = temp_db_path("small_order");
    auto dm = DiskManager::open(path);
    ASSERT_TRUE(dm.has_value());
    BufferPool pool(dm->get(), 64);

    // Force small order (max_order = 4) to exercise multi-level splits, merges, and root collapse.
    auto tree_res = BPlusTree::create(&pool, DataType::INT64, /*unique=*/true, nullptr, nullptr,
                                      {}, /*max_order=*/4);
    ASSERT_TRUE(tree_res.has_value());
    BPlusTree& tree = *tree_res;

    constexpr std::size_t N = 250;
    std::vector<int64_t> keys(N);
    std::iota(keys.begin(), keys.end(), 1);
    std::mt19937 rng(42);
    std::shuffle(keys.begin(), keys.end(), rng);

    for (int64_t k : keys) {
        RID rid{static_cast<PageID>(k / 10), static_cast<SlotID>(k % 10)};
        ASSERT_TRUE(tree.insert(Value{k}, rid).has_value()) << "Failed inserting key " << k;
    }

    // Duplicate key rejected in unique mode
    auto dup = tree.insert(Value{int64_t{42}}, RID{99, 1});
    ASSERT_FALSE(dup.has_value());
    EXPECT_EQ(dup.error().code, ErrorCode::DuplicateKey);

    // Verify every key can be found
    for (int64_t k = 1; k <= static_cast<int64_t>(N); ++k) {
        auto found = tree.find(Value{k});
        ASSERT_TRUE(found.has_value());
        ASSERT_TRUE(found->has_value()) << "Missing key " << k;
        EXPECT_EQ((*found)->page_id, static_cast<PageID>(k / 10));
        EXPECT_EQ((*found)->slot_id, static_cast<SlotID>(k % 10));
    }

    // Range scan [50, 120]
    auto it = tree.range_scan(Value{int64_t{50}}, Value{int64_t{120}}, true, true);
    int64_t expected = 50;
    while (true) {
        auto item = it.next();
        ASSERT_TRUE(item.has_value());
        if (!item->has_value()) {
            break;
        }
        EXPECT_EQ(std::get<int64_t>((*item)->key), expected);
        ++expected;
    }
    EXPECT_EQ(expected, 121);

    // Delete 200 keys in shuffled order to trigger borrowing, merging, and root collapse
    std::shuffle(keys.begin(), keys.end(), rng);
    for (std::size_t i = 0; i < 200; ++i) {
        auto removed = tree.remove(Value{keys[i]});
        ASSERT_TRUE(removed.has_value());
        EXPECT_TRUE(*removed);
    }

    auto remaining = tree.count_entries();
    ASSERT_TRUE(remaining.has_value());
    EXPECT_EQ(*remaining, 50U);

    // Verify deleted keys are gone and remaining keys are intact
    for (std::size_t i = 0; i < 200; ++i) {
        auto found = tree.find(Value{keys[i]});
        ASSERT_TRUE(found.has_value());
        EXPECT_FALSE(found->has_value());
    }
    for (std::size_t i = 200; i < N; ++i) {
        auto found = tree.find(Value{keys[i]});
        ASSERT_TRUE(found.has_value());
        EXPECT_TRUE(found->has_value());
    }

    // Delete all remaining keys
    for (std::size_t i = 200; i < N; ++i) {
        auto removed = tree.remove(Value{keys[i]});
        ASSERT_TRUE(removed.has_value());
        EXPECT_TRUE(*removed);
    }
    EXPECT_EQ(*tree.count_entries(), 0U);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(BPlusTree, StringAndDuplicateKeysPersistAcrossReopen)
{
    const auto path = temp_db_path("strings_dups");
    PageID root_pid = INVALID_PAGE_ID;

    {
        auto dm = DiskManager::open(path);
        ASSERT_TRUE(dm.has_value());
        BufferPool pool(dm->get(), 32);

        auto tree_res = BPlusTree::create(&pool, DataType::VARCHAR, /*unique=*/false, nullptr,
                                          nullptr, {}, /*max_order=*/6);
        ASSERT_TRUE(tree_res.has_value());
        BPlusTree& tree = *tree_res;

        for (int i = 0; i < 20; ++i) {
            ASSERT_TRUE(tree.insert(Value{std::string{"dup_key"}},
                                    RID{1, static_cast<SlotID>(i)})
                            .has_value());
        }
        ASSERT_TRUE(tree.insert(Value{std::string{"apple"}}, RID{2, 1}).has_value());
        ASSERT_TRUE(tree.insert(Value{std::string{"zebra"}}, RID{3, 1}).has_value());
        root_pid = tree.root_page_id();
        ASSERT_TRUE(pool.flush_all().has_value());
    }

    // Reopen from disk and verify
    {
        auto dm = DiskManager::open(path);
        ASSERT_TRUE(dm.has_value());
        BufferPool pool(dm->get(), 32);
        BPlusTree tree(&pool, root_pid, DataType::VARCHAR, /*unique=*/false);

        auto dups = tree.find_all(Value{std::string{"dup_key"}});
        ASSERT_TRUE(dups.has_value());
        EXPECT_EQ(dups->size(), 20U);

        auto apple = tree.find(Value{std::string{"apple"}});
        ASSERT_TRUE(apple.has_value());
        ASSERT_TRUE(apple->has_value());
        EXPECT_EQ(**apple, (RID{2, 1}));

        // Remove exact (key, rid)
        auto rm = tree.remove(Value{std::string{"dup_key"}}, RID{1, 5});
        ASSERT_TRUE(rm.has_value());
        EXPECT_TRUE(*rm);
        EXPECT_EQ(tree.find_all(Value{std::string{"dup_key"}})->size(), 19U);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}
