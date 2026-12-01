#include <filesystem>
#include <fstream>
#include <string>

#include <gtest/gtest.h>

#include "tinydb/database.hpp"

using namespace tinydb;

namespace {

std::filesystem::path temp_db_path(const std::string& name)
{
    auto p = std::filesystem::temp_directory_path() / ("tinydb_rec_" + name + ".db");
    std::filesystem::remove(p);
    std::filesystem::remove(std::filesystem::path(p.string() + ".wal"));
    return p;
}

} // namespace

TEST(CrashRecovery, CommittedSurvivesNoForceAndUncommittedRolledBackAfterSteal)
{
    const auto path = temp_db_path("steal_noforce");

    // Step 1: Initialize schema and commit baseline data cleanly.
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;
        ASSERT_TRUE(db.execute("CREATE TABLE ledger (id INT PRIMARY KEY, amount INT NOT NULL);")
                        .has_value());
        ASSERT_TRUE(db.execute("CREATE INDEX idx_amt ON ledger (amount);").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO ledger VALUES (1, 100), (2, 200), (3, 300);")
                        .has_value());
        ASSERT_TRUE(db.checkpoint().has_value());
    }

    // Step 2: Reopen, commit Txn A (NO-FORCE: dirty data pages NOT flushed to .db yet,
    // only WAL is flushed on COMMIT!), then start Txn B, modify data, FORCE dirty pages
    // to disk (STEAL!), and crash abruptly without committing Txn B.
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;

        // Txn A: committed
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO ledger VALUES (4, 400);").has_value());
        ASSERT_TRUE(db.execute("UPDATE ledger SET amount = 150 WHERE id = 1;").has_value());
        ASSERT_TRUE(db.execute("COMMIT;").has_value());

        // Txn B: uncommitted loser
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO ledger VALUES (5, 500), (6, 600);").has_value());
        ASSERT_TRUE(db.execute("UPDATE ledger SET amount = 9999 WHERE id = 2;").has_value());
        ASSERT_TRUE(db.execute("DELETE FROM ledger WHERE id = 3;").has_value());

        // Flush dirty pages (BufferPool steal enforces WAL flush first) and crash!
        ASSERT_TRUE(db.buffer_pool()->flush_all().has_value());
        db.simulate_crash();
    }

    // Step 3: Reopen database -> ARIES Analysis, Redo, Undo must restore exact committed state.
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        const auto st = db.stats();
        EXPECT_GE(st.last_recovery.committed_txns, 1U);
        EXPECT_GE(st.last_recovery.undone_ops, 1U);

        auto res = db.execute("SELECT id, amount FROM ledger ORDER BY id ASC;");
        ASSERT_TRUE(res.has_value()) << res.error().message;
        ASSERT_EQ(res->rows.size(), 4U);
        EXPECT_EQ(res->rows[0][0], Value{int64_t{1}});
        EXPECT_EQ(res->rows[0][1], Value{int64_t{150}}); // Txn A update survived
        EXPECT_EQ(res->rows[1][0], Value{int64_t{2}});
        EXPECT_EQ(res->rows[1][1], Value{int64_t{200}}); // Txn B update undone
        EXPECT_EQ(res->rows[2][0], Value{int64_t{3}});
        EXPECT_EQ(res->rows[2][1], Value{int64_t{300}}); // Txn B delete undone
        EXPECT_EQ(res->rows[3][0], Value{int64_t{4}});
        EXPECT_EQ(res->rows[3][1], Value{int64_t{400}}); // Txn A insert survived

        // Verify PK and secondary B+ Tree indexes match recovered state
        auto pk4 = db.execute("SELECT amount FROM ledger WHERE id = 4;");
        ASSERT_TRUE(pk4.has_value());
        EXPECT_TRUE(pk4->used_index);
        ASSERT_EQ(pk4->rows.size(), 1U);
        EXPECT_EQ(pk4->rows[0][0], Value{int64_t{400}});

        auto ghost = db.execute("SELECT id FROM ledger WHERE id = 5;");
        ASSERT_TRUE(ghost.has_value());
        EXPECT_TRUE(ghost->used_index);
        EXPECT_TRUE(ghost->rows.empty());

        auto bad_amt = db.execute("SELECT id FROM ledger WHERE amount = 9999;");
        ASSERT_TRUE(bad_amt.has_value());
        EXPECT_TRUE(bad_amt->used_index);
        EXPECT_TRUE(bad_amt->rows.empty());
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(CrashRecovery, PureRedoWhenCommittedDirtyPagesNeverReachedDisk)
{
    const auto path = temp_db_path("pure_redo");

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;
        ASSERT_TRUE(db.execute("CREATE TABLE kv (k INT PRIMARY KEY, v VARCHAR(64));").has_value());
        ASSERT_TRUE(db.checkpoint().has_value());
    }

    // Commit 25 inserts without flushing buffer pool pages, then simulate crash!
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;

        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        for (int i = 1; i <= 25; ++i) {
            ASSERT_TRUE(db.execute("INSERT INTO kv VALUES (" + std::to_string(i) + ", 'val_" +
                                   std::to_string(i) + "');")
                            .has_value());
        }
        ASSERT_TRUE(db.execute("COMMIT;").has_value());
        // Crash immediately before buffer pool flushes dirty pages!
        db.simulate_crash();
    }

    // Reopen and confirm ARIES Redo reconstructed all 25 rows from WAL
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        EXPECT_GT(db.stats().last_recovery.redone_ops, 0U);
        auto res = db.execute("SELECT k, v FROM kv ORDER BY k ASC;");
        ASSERT_TRUE(res.has_value());
        ASSERT_EQ(res->rows.size(), 25U);
        EXPECT_EQ(res->rows[0][0], Value{int64_t{1}});
        EXPECT_EQ(res->rows[24][0], Value{int64_t{25}});
        EXPECT_EQ(res->rows[24][1], Value{std::string{"val_25"}});
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(CrashRecovery, ToleratesTornWalTailWrite)
{
    const auto path = temp_db_path("torn_wal");

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;
        ASSERT_TRUE(db.execute("CREATE TABLE t (id INT PRIMARY KEY, s VARCHAR(32));").has_value());
        ASSERT_TRUE(db.checkpoint().has_value());

        ASSERT_TRUE(db.execute("INSERT INTO t VALUES (1, 'safe');").has_value());
        db.simulate_crash();
    }

    // Append truncated / corrupt trailing bytes to WAL file to simulate mid-write crash.
    {
        std::ofstream wal(path.string() + ".wal", std::ios::binary | std::ios::app);
        const char garbage[] = "\x4C\x41\x57\x54\xFF\x00\x00\x00corrupt_tail";
        wal.write(garbage, sizeof(garbage) - 1);
    }

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        auto res = db.execute("SELECT id, s FROM t WHERE id = 1;");
        ASSERT_TRUE(res.has_value());
        ASSERT_EQ(res->rows.size(), 1U);
        EXPECT_EQ(res->rows[0][1], Value{std::string{"safe"}});
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}
