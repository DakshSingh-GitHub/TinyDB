#include <algorithm>
#include <cstring>
#include <filesystem>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "tinydb/common/serializer.hpp"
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
            uint16_t flags_leaf = 0;
            std::memcpy(&flags_leaf, g->data().data() + 24, sizeof(flags_leaf));
            const std::size_t child0_off =
                (flags_leaf & BPlusTree::BTREE_FLAG_PACKED_FIXED) ? 32U
                : (flags_leaf & BPlusTree::BTREE_FLAG_SLOTTED)    ? 36U
                                                                   : 47U;
            std::memcpy(g->data().data() + child0_off, &root_pid, sizeof(root_pid));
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

TEST(BPlusTree, Phase7InPlacePackedFixedKeysInsertLookupDeleteSplitMerge)
{
    const auto path = temp_db_path("phase7_packed_fixed");
    {
        auto dm = DiskManager::open(path);
        ASSERT_TRUE(dm.has_value());
        BufferPool pool(dm->get(), 64);

        // 1. INT64 unique tree: 10,000 keys with splits, lookups, descending scan, deletes & merges.
        auto int_tree_res = BPlusTree::create(&pool, DataType::INT64, /*unique=*/true);
        ASSERT_TRUE(int_tree_res.has_value());
        BPlusTree& int_tree = *int_tree_res;

        constexpr int64_t kCount = 10000;
        for (int64_t k = 0; k < kCount; ++k) {
            const int64_t key = (k * 2654435761LL) % kCount;
            ASSERT_TRUE(int_tree.insert(Value{key}, RID{static_cast<PageID>(key / 100 + 1),
                                                        static_cast<SlotID>(key % 100)})
                            .has_value());
        }
        // Verify packed fixed-width flag is active on root/internal/leaf pages.
        {
            auto g = pool.fetch_page_read(int_tree.root_page_id());
            ASSERT_TRUE(g.has_value());
            uint16_t flags_leaf = 0;
            std::memcpy(&flags_leaf, g->data().data() + 24, sizeof(flags_leaf));
            EXPECT_NE(flags_leaf & BPlusTree::BTREE_FLAG_PACKED_FIXED, 0U);
        }

        EXPECT_EQ(*int_tree.count_entries(), static_cast<std::size_t>(kCount));
        for (int64_t k = 0; k < kCount; k += 17) {
            auto f = int_tree.find(Value{k});
            ASSERT_TRUE(f.has_value());
            ASSERT_TRUE(f->has_value());
            EXPECT_EQ((*f)->page_id, static_cast<PageID>(k / 100 + 1));
            EXPECT_EQ((*f)->slot_id, static_cast<SlotID>(k % 100));
        }

        // Descending range scan.
        auto desc = int_tree.range_scan(Value{int64_t{500}}, Value{int64_t{520}}, true, true, true);
        int64_t expected = 520;
        while (true) {
            auto item = desc.next();
            ASSERT_TRUE(item.has_value());
            if (!item->has_value()) break;
            EXPECT_EQ(std::get<int64_t>((*item)->key), expected--);
        }
        EXPECT_EQ(expected, 499);

        // Delete 8,000 keys to trigger merges/redistribution.
        for (int64_t k = 0; k < 8000; ++k) {
            auto rem = int_tree.remove(Value{k});
            ASSERT_TRUE(rem.has_value());
            EXPECT_TRUE(*rem);
        }
        EXPECT_EQ(*int_tree.count_entries(), 2000U);
        EXPECT_FALSE(int_tree.find(Value{int64_t{42}})->has_value());
        EXPECT_TRUE(int_tree.find(Value{int64_t{9500}})->has_value());

        // 2. DOUBLE non-unique tree with duplicate keys.
        auto dbl_tree_res = BPlusTree::create(&pool, DataType::DOUBLE, /*unique=*/false);
        ASSERT_TRUE(dbl_tree_res.has_value());
        BPlusTree& dbl_tree = *dbl_tree_res;
        for (int i = 0; i < 400; ++i) {
            ASSERT_TRUE(dbl_tree.insert(Value{static_cast<double>(i % 20) * 0.5},
                                        RID{2, static_cast<SlotID>(i)})
                            .has_value());
        }
        EXPECT_EQ(dbl_tree.find_all(Value{2.5})->size(), 20U);
        EXPECT_TRUE(pool.flush_all().has_value());
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(BPlusTree, Phase7InPlaceSlottedVarcharCompactionAndRecovery)
{
    const auto path = temp_db_path("phase7_slotted_varchar");
    {
        auto dm = DiskManager::open(path);
        ASSERT_TRUE(dm.has_value());
        BufferPool pool(dm->get(), 32);

        auto tree_res = BPlusTree::create(&pool, DataType::VARCHAR, /*unique=*/true);
        ASSERT_TRUE(tree_res.has_value());
        BPlusTree& tree = *tree_res;

        // Verify slotted flag is active on VARCHAR leaf.
        {
            auto g = pool.fetch_page_read(tree.root_page_id());
            ASSERT_TRUE(g.has_value());
            uint16_t flags_leaf = 0;
            std::memcpy(&flags_leaf, g->data().data() + 24, sizeof(flags_leaf));
            EXPECT_NE(flags_leaf & BPlusTree::BTREE_FLAG_SLOTTED, 0U);
        }

        // Insert/delete cycles with 40-byte VARCHAR keys to force fragmentation & in-page compaction.
        const std::string pad(32, 'x');
        for (int i = 0; i < 40; ++i) {
            const std::string key = "k_" + std::to_string(1000 + i) + "_" + pad;
            ASSERT_TRUE(tree.insert(Value{key}, RID{1, static_cast<SlotID>(i)}).has_value());
        }
        for (int round = 0; round < 10; ++round) {
            for (int i = 0; i < 30; ++i) {
                const std::string key = "k_" + std::to_string(1000 + i) + "_" + pad;
                ASSERT_TRUE(tree.remove(Value{key}).has_value());
            }
            for (int i = 0; i < 30; ++i) {
                const std::string key = "k_" + std::to_string(1000 + i) + "_" + pad;
                ASSERT_TRUE(tree.insert(Value{key}, RID{static_cast<PageID>(round + 2),
                                                         static_cast<SlotID>(i)})
                                .has_value());
            }
        }
        EXPECT_EQ(*tree.count_entries(), 40U);

        // Verify physiological apply_leaf_insert / apply_leaf_delete directly on slotted page bytes.
        std::array<std::byte, PAGE_SIZE> page_copy{};
        {
            auto g = pool.fetch_page_read(tree.root_page_id());
            ASSERT_TRUE(g.has_value());
            std::memcpy(page_copy.data(), g->data().data(), PAGE_SIZE);
        }
        const Value rec_key{std::string{"zzz_recovery_key_"} + pad};
        const RID rec_rid{99, 7};
        std::vector<std::byte> entry(serialized_value_size(rec_key) + 6);
        BinaryWriter ew(entry);
        ASSERT_TRUE(ew.write_value(rec_key).has_value());
        ASSERT_TRUE(ew.write_rid(rec_rid).has_value());

        ASSERT_TRUE(BPlusTree::apply_leaf_insert(page_copy, entry).has_value());
        ASSERT_TRUE(BPlusTree::apply_leaf_delete(page_copy, entry).has_value());
        {
            auto g = pool.fetch_page_write(tree.root_page_id());
            ASSERT_TRUE(g.has_value());
            std::memcpy(g->data().data(), page_copy.data(), PAGE_SIZE);
        }
        EXPECT_EQ(*tree.count_entries(), 40U);
        EXPECT_FALSE(tree.find(rec_key)->has_value());
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}
