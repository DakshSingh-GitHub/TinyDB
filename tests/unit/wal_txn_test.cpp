#include <array>
#include <cstring>
#include <filesystem>
#include <string>

#include <gtest/gtest.h>

#include "tinydb/common/serializer.hpp"
#include "tinydb/storage/buffer_pool.hpp"
#include "tinydb/storage/disk_manager.hpp"
#include "tinydb/storage/slotted_page.hpp"
#include "tinydb/transaction/transaction_manager.hpp"
#include "tinydb/transaction/wal_manager.hpp"

using namespace tinydb;
using namespace tinydb::storage;
using namespace tinydb::transaction;

namespace {

std::filesystem::path temp_db_path(const std::string& name)
{
    auto p = std::filesystem::temp_directory_path() / ("tinydb_wal_" + name + ".db");
    std::filesystem::remove(p);
    std::filesystem::remove(std::filesystem::path(p.string() + ".wal"));
    return p;
}

} // namespace

TEST(TransactionManager, CommitAbortAndAriesRecovery)
{
    const auto path = temp_db_path("aries");

    PageID heap_pid = INVALID_PAGE_ID;
    SlotID slot0 = 0;
    SlotID slot1 = 0;

    // Session 1: Commit txn1 (without flushing buffer pool to disk!), start txn2, write dirty page
    // to disk, and simulate crash without committing txn2.
    {
        auto dm = DiskManager::open(path);
        ASSERT_TRUE(dm.has_value());
        WALManager wal(dm->get());
        BufferPool pool(dm->get(), 16, &wal);
        TransactionManager tm(&pool, &wal);

        // Txn 1: initialize page + insert tuple A, then COMMIT (WAL flushed, data page NOT flushed)
        auto t1 = tm.begin();
        ASSERT_TRUE(t1.has_value());
        {
            auto g = pool.new_page(heap_pid);
            ASSERT_TRUE(g.has_value());
            std::array<std::byte, PAGE_SIZE> before{};
            SlottedPage sp(g->data());
            sp.init(heap_pid);
            auto lsn_init = tm.log_page_write(**t1, heap_pid, before, g->const_data());
            ASSERT_TRUE(lsn_init.has_value());
            sp.set_lsn(*lsn_init);

            auto bytes_a = *serialize_tuple(Tuple{int64_t{1}, std::string{"committed"}});
            auto s = sp.insert_tuple(bytes_a);
            ASSERT_TRUE(s.has_value());
            slot0 = *s;
            auto lsn_ins = tm.log_insert(**t1, heap_pid, slot0, bytes_a);
            ASSERT_TRUE(lsn_ins.has_value());
            sp.set_lsn(*lsn_ins);
        }
        ASSERT_TRUE(tm.commit(**t1).has_value());

        // Txn 2: insert tuple B, force dirty page flush (steal!), DO NOT COMMIT -> crash!
        auto t2 = tm.begin();
        ASSERT_TRUE(t2.has_value());
        {
            auto g = pool.fetch_page_write(heap_pid);
            ASSERT_TRUE(g.has_value());
            SlottedPage sp(g->data());
            auto bytes_b = *serialize_tuple(Tuple{int64_t{2}, std::string{"uncommitted"}});
            auto s = sp.insert_tuple(bytes_b);
            ASSERT_TRUE(s.has_value());
            slot1 = *s;
            auto lsn_ins = tm.log_insert(**t2, heap_pid, slot1, bytes_b);
            ASSERT_TRUE(lsn_ins.has_value());
            sp.set_lsn(*lsn_ins);
        }
        // Flush dirty page to simulate buffer pool steal before crash.
        ASSERT_TRUE(pool.flush_page(heap_pid).has_value());
    }

    // Session 2: Reopen & run ARIES recovery.
    {
        auto dm = DiskManager::open(path);
        ASSERT_TRUE(dm.has_value());
        WALManager wal(dm->get());
        BufferPool pool(dm->get(), 16, &wal);
        TransactionManager tm(&pool, &wal);

        auto stats = tm.recover();
        ASSERT_TRUE(stats.has_value());
        EXPECT_EQ(stats->committed_txns, 1U);
        EXPECT_EQ(stats->undone_ops, 1U);

        auto rg = pool.fetch_page_read(heap_pid);
        ASSERT_TRUE(rg.has_value());
        ConstSlottedPage csp(rg->data());
        auto t0_bytes = csp.get_tuple(slot0);
        ASSERT_TRUE(t0_bytes.has_value());
        auto t0 = deserialize_tuple(*t0_bytes);
        ASSERT_TRUE(t0.has_value());
        EXPECT_EQ((*t0)[0], Value{int64_t{1}});
        EXPECT_EQ((*t0)[1], Value{std::string{"committed"}});

        // Uncommitted slot1 must be rolled back (tombstoned).
        EXPECT_TRUE(csp.is_slot_deleted(slot1));
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}
