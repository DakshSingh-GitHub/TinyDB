#include <atomic>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinydb/index/bplus_tree.hpp"
#include "tinydb/storage/arc_replacer.hpp"
#include "tinydb/storage/buffer_pool.hpp"
#include "tinydb/storage/disk_manager.hpp"
#include "tinydb/storage/slotted_page.hpp"
#include "tinydb/transaction/lock_manager.hpp"
#include "tinydb/transaction/mvcc.hpp"

using namespace tinydb;
using namespace tinydb::storage;
using namespace tinydb::transaction;

namespace {

std::filesystem::path temp_db_path(const std::string& name)
{
    auto p = std::filesystem::temp_directory_path() / ("tinydb_conc_" + name + ".db");
    std::filesystem::remove(p);
    std::filesystem::remove(std::filesystem::path(p.string() + ".wal"));
    return p;
}

} // namespace

TEST(BufferPoolConcurrency, ArcAdaptationAndConcurrentFetch)
{
    ARCReplacer arc(4);
    for (FrameID f = 0; f < 4; ++f) {
        arc.record_access(f, f + 10);
        arc.set_evictable(f, true);
    }
    EXPECT_EQ(arc.evictable_count(), 4U);

    // Evict one from T1 -> goes to B1.
    auto v1 = arc.evict();
    ASSERT_TRUE(v1.has_value());
    EXPECT_EQ(v1->second, 10U);

    // Re-accessing ghost page 10 in B1 should adapt target_p upward.
    arc.record_access(v1->first, 10);
    EXPECT_GE(arc.target_p(), 1U);

    // Multi-threaded BufferPool stress test with ARC.
    const auto path = temp_db_path("bp_mt");
    auto dm = DiskManager::open(path);
    ASSERT_TRUE(dm.has_value());

    BufferPool pool(dm->get(), 8, nullptr, ReplacementPolicy::ARC);
    std::vector<PageID> pages;
    for (int i = 0; i < 16; ++i) {
        PageID pid = INVALID_PAGE_ID;
        auto g = pool.new_page(pid);
        ASSERT_TRUE(g.has_value());
        SlottedPage sp(g->data());
        sp.init(pid);
        pages.push_back(pid);
    }

    std::vector<std::thread> threads;
    std::atomic<int> failures{0};
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t]() {
            for (int iter = 0; iter < 50; ++iter) {
                const PageID pid = pages[static_cast<std::size_t>((t * 7 + iter) % 16)];
                if (iter % 4 == 0) {
                    auto wg = pool.fetch_page_write(pid);
                    if (!wg.has_value()) {
                        ++failures;
                        continue;
                    }
                    SlottedPage sp(wg->data());
                    sp.set_lsn(static_cast<LSN>(iter + 1));
                } else {
                    auto rg = pool.fetch_page_read(pid);
                    if (!rg.has_value()) {
                        ++failures;
                        continue;
                    }
                    ConstSlottedPage sp(rg->data());
                    EXPECT_EQ(sp.page_id(), pid);
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(pool.pinned_count(), 0U);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(LockManagerTest, IntentLockCompatibilityAndUpgrade)
{
    LockManager lm(4); // Small initial bucket count to exercise dynamic resizing.

    // Compatibility checks
    EXPECT_TRUE(LockManager::is_compatible(LockMode::IS, LockMode::IS));
    EXPECT_TRUE(LockManager::is_compatible(LockMode::IS, LockMode::IX));
    EXPECT_TRUE(LockManager::is_compatible(LockMode::IS, LockMode::S));
    EXPECT_TRUE(LockManager::is_compatible(LockMode::IS, LockMode::SIX));
    EXPECT_FALSE(LockManager::is_compatible(LockMode::IS, LockMode::X));
    EXPECT_TRUE(LockManager::is_compatible(LockMode::IX, LockMode::IX));
    EXPECT_FALSE(LockManager::is_compatible(LockMode::IX, LockMode::S));
    EXPECT_FALSE(LockManager::is_compatible(LockMode::S, LockMode::SIX));

    const auto tbl = LockResource::table(1);
    ASSERT_TRUE(lm.lock(1, tbl, LockMode::IS).has_value());
    ASSERT_TRUE(lm.lock(2, tbl, LockMode::IX).has_value());
    EXPECT_TRUE(lm.holds_lock(1, tbl, LockMode::IS));
    EXPECT_TRUE(lm.holds_lock(2, tbl, LockMode::IX));

    // Upgrade T1 from IS -> S after T2 unlocks IX.
    ASSERT_TRUE(lm.unlock(2, tbl).has_value());
    ASSERT_TRUE(lm.lock(1, tbl, LockMode::S).has_value());
    EXPECT_TRUE(lm.holds_lock(1, tbl, LockMode::S));

    // Insert enough distinct resources to trigger rehash.
    for (uint32_t i = 0; i < 32; ++i) {
        ASSERT_TRUE(lm.lock(1, LockResource::tuple(RID{1, static_cast<SlotID>(i)}), LockMode::S)
                        .has_value());
    }
    EXPECT_GT(lm.bucket_count(), 4U);

    lm.unlock_all(1);
    EXPECT_EQ(lm.resource_count(), 0U);
}

TEST(LockManagerTest, WaitForGraphDetectsDeadlock)
{
    LockManager lm;
    const auto r1 = LockResource::tuple(RID{1, 0});
    const auto r2 = LockResource::tuple(RID{1, 1});

    ASSERT_TRUE(lm.lock(1, r1, LockMode::X).has_value());
    ASSERT_TRUE(lm.lock(2, r2, LockMode::X).has_value());

    std::atomic<int> ready{0};
    std::atomic<bool> t1_deadlocked{false};
    std::atomic<bool> t2_deadlocked{false};

    std::thread th1([&]() {
        ready.fetch_add(1);
        while (ready.load() < 2) {
        }
        auto res = lm.lock(1, r2, LockMode::X, std::chrono::milliseconds(1000));
        if (!res && res.error().code == ErrorCode::Deadlock) {
            t1_deadlocked = true;
        }
        lm.unlock_all(1);
    });

    std::thread th2([&]() {
        ready.fetch_add(1);
        while (ready.load() < 2) {
        }
        auto res = lm.lock(2, r1, LockMode::X, std::chrono::milliseconds(1000));
        if (!res && res.error().code == ErrorCode::Deadlock) {
            t2_deadlocked = true;
        }
        lm.unlock_all(2);
    });

    th1.join();
    th2.join();

    // Exactly one (or at least one) transaction must be aborted with Deadlock.
    EXPECT_TRUE(t1_deadlocked.load() || t2_deadlocked.load());
}

TEST(BPlusTreeConcurrency, ConcurrentInsertsAndScansWithLatchCrabbing)
{
    const auto path = temp_db_path("bpt_mt");
    auto dm = DiskManager::open(path);
    ASSERT_TRUE(dm.has_value());

    BufferPool pool(dm->get(), 32);
    auto tree_res = index::BPlusTree::create(&pool, DataType::INT64, false, nullptr, nullptr, {}, 8);
    ASSERT_TRUE(tree_res.has_value());
    auto tree = std::move(*tree_res);

    constexpr int kThreads = 4;
    constexpr int kPerThread = 40;
    std::atomic<int> errors{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < kPerThread; ++i) {
                const int64_t key = static_cast<int64_t>(t * kPerThread + i);
                const RID rid{static_cast<PageID>(t + 1), static_cast<SlotID>(i)};
                if (!tree.insert(Value{key}, rid).has_value()) {
                    ++errors;
                }
                if (i % 5 == 0) {
                    auto f = tree.find(Value{key});
                    if (!f.has_value() || !f->has_value()) {
                        ++errors;
                    }
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }

    EXPECT_EQ(errors.load(), 0);
    auto cnt = tree.count_entries();
    ASSERT_TRUE(cnt.has_value());
    EXPECT_EQ(*cnt, static_cast<std::size_t>(kThreads * kPerThread));

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(MvccVisibility, PruneHistoryPreservesAbortedStatus)
{
    MvccManager mvcc;
    mvcc.register_txn(1, IsolationLevel::READ_COMMITTED);
    mvcc.register_txn(2, IsolationLevel::READ_COMMITTED);
    mvcc.mark_aborted(1);
    ASSERT_TRUE(mvcc.mark_committed(2).has_value());

    mvcc.prune_history(100);

    Snapshot snap = mvcc.take_snapshot(100, 101);
    MvccHeader aborted_hdr{};
    aborted_hdr.xmin = 1;
    aborted_hdr.xmax = INVALID_TXN_ID;
    EXPECT_FALSE(mvcc.is_visible(aborted_hdr, snap));

    MvccHeader committed_hdr{};
    committed_hdr.xmin = 2;
    committed_hdr.xmax = INVALID_TXN_ID;
    EXPECT_TRUE(mvcc.is_visible(committed_hdr, snap));
}
