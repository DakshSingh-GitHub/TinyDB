#include <filesystem>
#include <fstream>
#include <string>

#include <gtest/gtest.h>

#include "tinydb/database.hpp"
#include "tinydb/index/bplus_tree.hpp"
#include "tinydb/storage/slotted_page.hpp"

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

TEST(CrashRecovery, ForwardedUpdateSurvivesCrashAndPreservesIndex)
{
    const auto path = temp_db_path("forwarded_update");
    const std::string body_v1(1500, 'M');
    const std::string body_uncommitted(1500, 'U');
    RID orig_rid_10{};
    RID orig_rid_20{};

    // Step 1: Create table with PK + secondary index, fill pages, and checkpoint.
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;

        ASSERT_TRUE(
            db.execute("CREATE TABLE docs (id INT PRIMARY KEY, tag INT, body VARCHAR(4096));")
                .has_value());
        ASSERT_TRUE(db.execute("CREATE INDEX idx_docs_tag ON docs (tag);").has_value());

        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        for (int i = 1; i <= 40; ++i) {
            const std::string sql = "INSERT INTO docs VALUES (" + std::to_string(i) + ", " +
                                    std::to_string(i * 10) + ", '" + std::string(140, 'a') + "');";
            ASSERT_TRUE(db.execute(sql).has_value());
        }
        ASSERT_TRUE(db.execute("COMMIT;").has_value());
        ASSERT_TRUE(db.checkpoint().has_value());
    }

    // Step 2: Reopen, perform a committed forwarded update on id=10 (NO-FORCE: dirty pages
    // NOT flushed to disk), then simulate crash!
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;

        auto schema = db.table_schema("docs");
        ASSERT_TRUE(schema.has_value());
        ASSERT_GE(schema->indexes.size(), 2U);
        index::BPlusTree pk_tree(db.buffer_pool(), schema->indexes[0].root_page_id,
                                 schema->indexes[0].key_type, schema->indexes[0].is_unique);

        auto r10 = pk_tree.find(Value{int64_t{10}});
        ASSERT_TRUE(r10.has_value() && r10->has_value());
        orig_rid_10 = **r10;

        auto r20 = pk_tree.find(Value{int64_t{20}});
        ASSERT_TRUE(r20.has_value() && r20->has_value());
        orig_rid_20 = **r20;

        // Committed forwarded update (NO-FORCE: WAL flushed on COMMIT, data pages stay in pool).
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(
            db.execute("UPDATE docs SET body = '" + body_v1 + "' WHERE id = 10;").has_value());
        ASSERT_TRUE(db.execute("COMMIT;").has_value());

        db.simulate_crash();
    }

    // Step 3: Reopen and verify ARIES Redo reconstructed the forwarding pointer & indexes.
    // Then perform an uncommitted forwarded update on id=20 (STEAL: flush dirty pages) and crash.
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        const auto st = db.stats();
        EXPECT_GT(st.last_recovery.redone_ops, 0U);

        // Verify original slot for id=10 is forwarded (not tombstoned) and PK index still holds it.
        auto schema = db.table_schema("docs");
        ASSERT_TRUE(schema.has_value());
        index::BPlusTree pk_tree(db.buffer_pool(), schema->indexes[0].root_page_id,
                                 schema->indexes[0].key_type, schema->indexes[0].is_unique);
        auto after_rid_10 = pk_tree.find(Value{int64_t{10}});
        ASSERT_TRUE(after_rid_10.has_value() && after_rid_10->has_value());
        EXPECT_EQ(**after_rid_10, orig_rid_10);

        {
            auto guard = db.buffer_pool()->fetch_page_read(orig_rid_10.page_id);
            ASSERT_TRUE(guard.has_value());
            storage::ConstSlottedPage sp(guard->data());
            EXPECT_TRUE(sp.is_slot_forwarded(orig_rid_10.slot_id));
            auto fwd = sp.forwarded_rid(orig_rid_10.slot_id);
            ASSERT_TRUE(fwd.has_value());
            EXPECT_NE(fwd->page_id, orig_rid_10.page_id);
        }

        // IndexScan on PK and secondary index must find the committed forwarded update for id=10.
        auto pk_res = db.execute("SELECT id, body FROM docs WHERE id = 10;");
        ASSERT_TRUE(pk_res.has_value()) << pk_res.error().message;
        EXPECT_TRUE(pk_res->used_index);
        ASSERT_EQ(pk_res->rows.size(), 1U);
        EXPECT_EQ(std::get<std::string>(pk_res->rows[0][1]), body_v1);

        auto sec_res = db.execute("SELECT id, body FROM docs WHERE tag = 100;");
        ASSERT_TRUE(sec_res.has_value()) << sec_res.error().message;
        EXPECT_TRUE(sec_res->used_index);
        ASSERT_EQ(sec_res->rows.size(), 1U);
        EXPECT_EQ(std::get<std::string>(sec_res->rows[0][1]), body_v1);

        // Uncommitted forwarded update (STEAL: flush dirty pages to disk before crashing).
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(
            db.execute("UPDATE docs SET body = '" + body_uncommitted + "' WHERE id = 20;")
                .has_value());
        ASSERT_TRUE(db.buffer_pool()->flush_all().has_value());

        db.simulate_crash();
    }

    // Step 4: Reopen and verify ARIES Undo rolled back the uncommitted forwarded update on id=20
    // while keeping id=10 intact.
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        EXPECT_GT(db.stats().last_recovery.undone_ops, 0U);

        {
            auto guard = db.buffer_pool()->fetch_page_read(orig_rid_20.page_id);
            ASSERT_TRUE(guard.has_value());
            storage::ConstSlottedPage sp(guard->data());
            EXPECT_FALSE(sp.is_slot_forwarded(orig_rid_20.slot_id));
            EXPECT_FALSE(sp.is_slot_deleted(orig_rid_20.slot_id));
        }
        auto undo_res = db.execute("SELECT id, body FROM docs WHERE id = 20;");
        ASSERT_TRUE(undo_res.has_value()) << undo_res.error().message;
        EXPECT_TRUE(undo_res->used_index);
        ASSERT_EQ(undo_res->rows.size(), 1U);
        EXPECT_EQ(std::get<std::string>(undo_res->rows[0][1]), std::string(140, 'a'));

        auto pk_res = db.execute("SELECT id, body FROM docs WHERE id = 10;");
        ASSERT_TRUE(pk_res.has_value()) << pk_res.error().message;
        EXPECT_TRUE(pk_res->used_index);
        ASSERT_EQ(pk_res->rows.size(), 1U);
        EXPECT_EQ(std::get<std::string>(pk_res->rows[0][1]), body_v1);

        // All 40 rows must be intact.
        auto all_res = db.execute("SELECT id FROM docs ORDER BY id ASC;");
        ASSERT_TRUE(all_res.has_value());
        EXPECT_EQ(all_res->rows.size(), 40U);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}


TEST(CrashRecovery, OverflowTupleInsertUpdateRollbackAndCrashRecovery)
{
    const auto path = temp_db_path("overflow_recovery");
    const std::string big_v1(20000, 'A');
    const std::string big_v2(15000, 'B');
    const std::string big_aborted(12000, 'Z');

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        ASSERT_TRUE(
            db.execute("CREATE TABLE blobs (id INT PRIMARY KEY, data VARCHAR);").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO blobs VALUES (1, '" + big_v1 + "');").has_value());

        // Read back via IndexScan and SeqScan.
        auto r1 = db.execute("SELECT data FROM blobs WHERE id = 1;");
        ASSERT_TRUE(r1.has_value()) << r1.error().message;
        ASSERT_EQ(r1->rows.size(), 1U);
        EXPECT_EQ(std::get<std::string>(r1->rows[0][0]), big_v1);

        // Update to another >4KB payload and commit.
        ASSERT_TRUE(db.execute("UPDATE blobs SET data = '" + big_v2 + "' WHERE id = 1;").has_value());

        // Rollback an uncommitted >4KB update.
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(
            db.execute("UPDATE blobs SET data = '" + big_aborted + "' WHERE id = 1;").has_value());
        ASSERT_TRUE(db.execute("ROLLBACK;").has_value());

        // Crash before checkpoint to verify ARIES Redo of overflow pages.
        db.simulate_crash();
    }

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        auto r2 = db.execute("SELECT id, data FROM blobs WHERE id = 1;");
        ASSERT_TRUE(r2.has_value()) << r2.error().message;
        ASSERT_EQ(r2->rows.size(), 1U);
        EXPECT_EQ(std::get<std::string>(r2->rows[0][1]), big_v2);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(CrashRecovery, DropTableReclaimsPagesAndStopsFileGrowth)
{
    const auto path = temp_db_path("drop_reclaim");
    auto db_res = Database::open(path, Config{128, false});
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto& db = **db_res;

    PageID pages_after_first_cycle = 0;
    for (int cycle = 0; cycle < 5; ++cycle) {
        ASSERT_TRUE(
            db.execute("CREATE TABLE churn (id INT PRIMARY KEY, pad VARCHAR);").has_value());
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        for (int i = 1; i <= 120; ++i) {
            ASSERT_TRUE(db.execute("INSERT INTO churn VALUES (" + std::to_string(i) + ", '" +
                                   std::string(120, 'p') + "');")
                            .has_value());
        }
        ASSERT_TRUE(db.execute("COMMIT;").has_value());
        if (cycle == 0) {
            pages_after_first_cycle = db.stats().num_pages;
        }
        ASSERT_TRUE(db.execute("DROP TABLE churn;").has_value());
        EXPECT_GT(db.buffer_pool()->reusable_page_count(), 0U);
    }

    // Reusing freed pages must keep total page count bounded near the first cycle.
    EXPECT_LE(db.stats().num_pages, pages_after_first_cycle + 4);

    // Rolled-back DROP TABLE must NOT lose the table or prematurely corrupt its pages.
    ASSERT_TRUE(db.execute("CREATE TABLE keep_me (id INT PRIMARY KEY, v VARCHAR);").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO keep_me VALUES (7, 'safe');").has_value());
    ASSERT_TRUE(db.execute("BEGIN;").has_value());
    ASSERT_TRUE(db.execute("DROP TABLE keep_me;").has_value());
    ASSERT_TRUE(db.execute("ROLLBACK;").has_value());
    auto res = db.execute("SELECT v FROM keep_me WHERE id = 7;");
    ASSERT_TRUE(res.has_value()) << res.error().message;
    ASSERT_EQ(res->rows.size(), 1U);
    EXPECT_EQ(std::get<std::string>(res->rows[0][0]), "safe");

    db_res->reset();
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(CrashRecovery, PhysiologicalBTreeWalAndWalLoggedVacuumSurviveCrash)
{
    const auto path = temp_db_path("phys_btree_wal");
    uint64_t wal_bytes_for_50_inserts = 0;

    {
        auto db_res = Database::open(path, Config{64, false});
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;

        ASSERT_TRUE(
            db.execute("CREATE TABLE idx_t (id INT PRIMARY KEY, v INT, body VARCHAR);").has_value());
        ASSERT_TRUE(db.checkpoint().has_value());

        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        for (int i = 1; i <= 50; ++i) {
            ASSERT_TRUE(db.execute("INSERT INTO idx_t VALUES (" + std::to_string(i) + ", " +
                                   std::to_string(i * 10) + ", 'row');")
                            .has_value());
        }
        ASSERT_TRUE(db.execute("COMMIT;").has_value());
        wal_bytes_for_50_inserts = db.stats().wal_bytes;

        // 50 inserts with physiological B+Tree WAL should be far smaller than 50 * 8KB (400KB).
        EXPECT_LT(wal_bytes_for_50_inserts, 60000U);

        // Delete 10 rows and run WAL-logged VACUUM.
        ASSERT_TRUE(db.execute("DELETE FROM idx_t WHERE id <= 10;").has_value());
        auto vac = db.execute("VACUUM idx_t;");
        ASSERT_TRUE(vac.has_value());
        EXPECT_EQ(vac->affected_rows, 10U);

        // Uncommitted insert + delete before crash (tests physiological B+Tree Undo).
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO idx_t VALUES (999, 9990, 'loser');").has_value());
        ASSERT_TRUE(db.execute("DELETE FROM idx_t WHERE id = 25;").has_value());
        db.simulate_crash();
    }

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        auto all = db.execute("SELECT id FROM idx_t ORDER BY id ASC;");
        ASSERT_TRUE(all.has_value()) << all.error().message;
        EXPECT_EQ(all->rows.size(), 40U);

        // Row 25 must still exist via PK index, and row 999 must be gone.
        auto r25 = db.execute("SELECT v FROM idx_t WHERE id = 25;");
        ASSERT_TRUE(r25.has_value());
        ASSERT_EQ(r25->rows.size(), 1U);
        EXPECT_EQ(std::get<int64_t>(r25->rows[0][0]), 250);

        auto r999 = db.execute("SELECT v FROM idx_t WHERE id = 999;");
        ASSERT_TRUE(r999.has_value());
        EXPECT_TRUE(r999->rows.empty());
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(CrashRecovery, DetectsCorruptedHeapPageChecksum)
{
    const auto path = temp_db_path("heap_checksum");
    PageID heap_pid = INVALID_PAGE_ID;
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;
        ASSERT_TRUE(db.execute("CREATE TABLE chk (id INT PRIMARY KEY, s VARCHAR);").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO chk VALUES (1, 'integrity_test');").has_value());
        auto schema = db.table_schema("chk");
        ASSERT_TRUE(schema.has_value());
        heap_pid = schema->first_heap_page_id;
        ASSERT_NE(heap_pid, INVALID_PAGE_ID);
    }

    // Flip a payload byte on disk inside the heap page.
    {
        std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
        ASSERT_TRUE(f.is_open());
        const std::streamoff pos =
            static_cast<std::streamoff>(heap_pid) * static_cast<std::streamoff>(PAGE_SIZE) + 4090;
        f.seekg(pos);
        char b = 0;
        f.read(&b, 1);
        b = static_cast<char>(b ^ 0xFF);
        f.seekp(pos);
        f.write(&b, 1);
        f.flush();
    }

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;
        auto q = db.execute("SELECT * FROM chk;");
        ASSERT_FALSE(q.has_value());
        EXPECT_EQ(q.error().code, ErrorCode::CorruptPage);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(CrashRecovery, Phase6EncryptedDbRoundTripCrashRecoveryAndTamperDetection)
{
    const auto path = temp_db_path("phase6_encrypted");
    const auto wal_path = std::filesystem::path(path.string() + ".wal");
    const std::string key = "correct-horse-battery-staple-2026";
    const std::string secret_payload = "TOP_SECRET_CONFIDENTIAL_ROW_PAYLOAD_98765";

    PageID heap_pid = INVALID_PAGE_ID;
    {
        Config cfg{};
        cfg.encryption_key = key;
        auto db_res = Database::open(path, cfg);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        ASSERT_TRUE(db.execute("CREATE TABLE vault (id INT PRIMARY KEY, secret VARCHAR);").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO vault VALUES (1, '" + secret_payload + "');").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO vault VALUES (2, 'SECOND_SECRET_VALUE');").has_value());

        auto schema = db.table_schema("vault");
        ASSERT_TRUE(schema.has_value());
        heap_pid = schema->first_heap_page_id;
        ASSERT_NE(heap_pid, INVALID_PAGE_ID);

        // Simulate crash: leave encrypted WAL + uncommitted transaction on disk.
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO vault VALUES (3, 'UNCOMMITTED_SECRET');").has_value());
        db.simulate_crash();
    }

    // Raw .db and .wal files on disk must NOT contain plaintext secret strings.
    auto read_file_str = [](const std::filesystem::path& p) {
        std::ifstream ifs(p, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(ifs)),
                           std::istreambuf_iterator<char>());
    };
    const std::string raw_db = read_file_str(path);
    EXPECT_EQ(raw_db.substr(0, 4), "TDBE");
    EXPECT_EQ(raw_db.find(secret_payload), std::string::npos);
    EXPECT_EQ(raw_db.find("UNCOMMITTED_SECRET"), std::string::npos);
    if (std::filesystem::exists(wal_path)) {
        const std::string raw_wal = read_file_str(wal_path);
        EXPECT_EQ(raw_wal.find(secret_payload), std::string::npos);
        EXPECT_EQ(raw_wal.find("UNCOMMITTED_SECRET"), std::string::npos);
    }

    // Opening with empty or wrong key must fail with PermissionDenied.
    {
        auto no_key = Database::open(path);
        ASSERT_FALSE(no_key.has_value());
        EXPECT_EQ(no_key.error().code, ErrorCode::PermissionDenied);

        Config bad_cfg{};
        bad_cfg.encryption_key = "wrong-passphrase";
        auto bad_key = Database::open(path, bad_cfg);
        ASSERT_FALSE(bad_key.has_value());
        EXPECT_EQ(bad_key.error().code, ErrorCode::PermissionDenied);
    }

    // Reopen with correct key: ARIES recovery replays encrypted WAL and undoes txn 3.
    {
        Config cfg{};
        cfg.encryption_key = key;
        auto db_res = Database::open(path, cfg);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;
        auto q = db.execute("SELECT id, secret FROM vault ORDER BY id ASC;");
        ASSERT_TRUE(q.has_value()) << q.error().message;
        ASSERT_EQ(q->rows.size(), 2u);
        EXPECT_EQ(value_to_string(q->rows[0][1]), secret_payload);
        EXPECT_EQ(value_to_string(q->rows[1][1]), "SECOND_SECRET_VALUE");
    }

    // Read-only open on encrypted DB succeeds for SELECT and rejects writes.
    {
        Config ro_cfg{};
        ro_cfg.read_only = true;
        ro_cfg.encryption_key = key;
        auto ro_res = Database::open(path, ro_cfg);
        ASSERT_TRUE(ro_res.has_value()) << ro_res.error().message;
        auto q = (*ro_res)->execute("SELECT id FROM vault ORDER BY id ASC;");
        ASSERT_TRUE(q.has_value()) << q.error().message;
        EXPECT_EQ(q->rows.size(), 2u);
        auto w = (*ro_res)->execute("INSERT INTO vault VALUES (99, 'nope');");
        EXPECT_FALSE(w.has_value());
    }

    // Tamper 1 byte inside encrypted page slot -> must fail with CorruptPage.
    {
        std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
        ASSERT_TRUE(f.is_open());
        // Slot offset: 4096 (header) + heap_pid * 4128 + 12 (nonce) + 100 (ciphertext)
        const std::streamoff pos =
            4096 + static_cast<std::streamoff>(heap_pid) * 4128 + 112;
        f.seekg(pos);
        char b = 0;
        f.read(&b, 1);
        b = static_cast<char>(b ^ 0x01);
        f.seekp(pos);
        f.write(&b, 1);
        f.flush();
    }
    {
        Config cfg{};
        cfg.encryption_key = key;
        auto db_res = Database::open(path, cfg);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto q = (*db_res)->execute("SELECT * FROM vault;");
        ASSERT_FALSE(q.has_value());
        EXPECT_EQ(q.error().code, ErrorCode::CorruptPage);
    }

    // Opening a plaintext DB with an encryption key must fail with InvalidArgument.
    const auto plain_path = temp_db_path("phase6_plain_mismatch");
    {
        auto db_res = Database::open(plain_path);
        ASSERT_TRUE(db_res.has_value());
        ASSERT_TRUE((*db_res)->execute("CREATE TABLE t (id INT PRIMARY KEY);").has_value());
    }
    {
        Config enc_cfg{};
        enc_cfg.encryption_key = key;
        auto mismatch = Database::open(plain_path, enc_cfg);
        ASSERT_FALSE(mismatch.has_value());
        EXPECT_EQ(mismatch.error().code, ErrorCode::InvalidArgument);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(wal_path);
    std::filesystem::remove(plain_path);
    std::filesystem::remove(std::filesystem::path(plain_path.string() + ".wal"));
}
