#include <algorithm>
#include <cstring>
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

TEST(BPlusTree, RejectsCorruptNodeHeaders)
{
    const auto path = temp_db_path("corrupt_headers");
    auto dm = DiskManager::open(path);
    ASSERT_TRUE(dm.has_value());
    BufferPool pool(dm->get(), 16);

    auto tree_res = BPlusTree::create(&pool, DataType::INT64, /*unique=*/true);
    ASSERT_TRUE(tree_res.has_value());
    BPlusTree& tree = *tree_res;
    ASSERT_TRUE(tree.insert(Value{int64_t{10}}, RID{1, 0}).has_value());

    const PageID root_pid = tree.root_page_id();

    // 1. Corrupt stored_pid != page_id
    {
        auto g = pool.fetch_page_write(root_pid);
        ASSERT_TRUE(g.has_value());
        uint32_t bad_pid = root_pid + 99;
        std::memcpy(g->data().data() + 8, &bad_pid, sizeof(bad_pid));
    }
    auto res_pid = tree.find(Value{int64_t{10}});
    ASSERT_FALSE(res_pid.has_value());
    EXPECT_EQ(res_pid.error().code, ErrorCode::CorruptPage);

    // Restore stored_pid, corrupt is_leaf > 1
    {
        auto g = pool.fetch_page_write(root_pid);
        ASSERT_TRUE(g.has_value());
        std::memcpy(g->data().data() + 8, &root_pid, sizeof(root_pid));
        uint16_t bad_leaf = 2;
        std::memcpy(g->data().data() + 24, &bad_leaf, sizeof(bad_leaf));
    }
    auto res_leaf = tree.find(Value{int64_t{10}});
    ASSERT_FALSE(res_leaf.has_value());
    EXPECT_EQ(res_leaf.error().code, ErrorCode::CorruptPage);

    // Restore is_leaf = 1, corrupt key_count > PAGE_SIZE bounds
    {
        auto g = pool.fetch_page_write(root_pid);
        ASSERT_TRUE(g.has_value());
        uint16_t valid_leaf = 1;
        std::memcpy(g->data().data() + 24, &valid_leaf, sizeof(valid_leaf));
        uint16_t bad_count = 60000;
        std::memcpy(g->data().data() + 26, &bad_count, sizeof(bad_count));
    }
    auto res_count = tree.find(Value{int64_t{10}});
    ASSERT_FALSE(res_count.has_value());
    EXPECT_EQ(res_count.error().code, ErrorCode::CorruptPage);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(BPlusTree, DetectsCyclicLeafAndChildLinks)
{
    const auto path = temp_db_path("cyclic_links");
    auto dm = DiskManager::open(path);
    ASSERT_TRUE(dm.has_value());
    BufferPool pool(dm->get(), 16);

    // 1. Leaf cycle: single leaf whose next_page_id points to itself.
    {
        auto tree_res = BPlusTree::create(&pool, DataType::INT64, /*unique=*/true);
        ASSERT_TRUE(tree_res.has_value());
        BPlusTree& tree = *tree_res;
        ASSERT_TRUE(tree.insert(Value{int64_t{10}}, RID{1, 0}).has_value());

        const PageID root_pid = tree.root_page_id();
        {
            auto g = pool.fetch_page_write(root_pid);
            ASSERT_TRUE(g.has_value());
            std::memcpy(g->data().data() + 16, &root_pid, sizeof(root_pid));
            // Clear page checksum so this test specifically exercises cycle detection.
            g->data()[30] = std::byte{0};
            g->data()[31] = std::byte{0};
        }

        // find() for a key > all entries in the leaf must detect the leaf cycle.
        auto find_res = tree.find(Value{int64_t{99}});
        ASSERT_FALSE(find_res.has_value());
        EXPECT_EQ(find_res.error().code, ErrorCode::CorruptPage);

        // RangeIterator::next() must detect the leaf cycle when advancing.
        auto it = tree.range_scan();
        auto first = it.next();
        ASSERT_TRUE(first.has_value());
        ASSERT_TRUE(first->has_value());
        auto second = it.next();
        ASSERT_FALSE(second.has_value());
        EXPECT_EQ(second.error().code, ErrorCode::CorruptPage);
    }

    // 2. Internal child cycle: root internal node's first child points back to root.
    {
        auto tree_res = BPlusTree::create(&pool, DataType::INT64, /*unique=*/true, nullptr,
                                          nullptr, {}, /*max_order=*/4);
        ASSERT_TRUE(tree_res.has_value());
        BPlusTree& tree = *tree_res;
        for (int64_t k = 1; k <= 5; ++k) {
            ASSERT_TRUE(tree.insert(Value{k}, RID{1, static_cast<SlotID>(k)}).has_value());
        }

        const PageID root_pid = tree.root_page_id();
        {
            auto g = pool.fetch_page_write(root_pid);
            ASSERT_TRUE(g.has_value());
            // Header (32) + 1 INT64 key (1+8) + RID (6) = offset 47 for children[0].
            std::memcpy(g->data().data() + 47, &root_pid, sizeof(root_pid));
            // Clear page checksum so this test specifically exercises cycle detection.
            g->data()[30] = std::byte{0};
            g->data()[31] = std::byte{0};
        }

        // find() -> find_leaf_page() must detect the child cycle.
        auto find_res = tree.find(Value{int64_t{1}});
        ASSERT_FALSE(find_res.has_value());
        EXPECT_EQ(find_res.error().code, ErrorCode::CorruptPage);

        // range_scan() with no low bound -> find_leftmost_leaf() must detect the child cycle.
        auto it = tree.range_scan();
        auto next_res = it.next();
        ASSERT_FALSE(next_res.has_value());
        EXPECT_EQ(next_res.error().code, ErrorCode::CorruptPage);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}
