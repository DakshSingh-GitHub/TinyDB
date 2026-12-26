#include <atomic>
#include <filesystem>
#include <string>
#include <thread>

#include <gtest/gtest.h>

#include "tinydb/database.hpp"

using namespace tinydb;

namespace {

std::filesystem::path temp_db_path(const std::string& name)
{
    auto p = std::filesystem::temp_directory_path() / ("tinydb_mvcc_int_" + name + ".db");
    std::filesystem::remove(p);
    std::filesystem::remove(std::filesystem::path(p.string() + ".wal"));
    return p;
}

} // namespace

TEST(MvccIntegration, SnapshotIsolationRepeatableRead)
{
    const auto path = temp_db_path("snapshot_rr");
    auto db_res = Database::open(path, Config{32, false});
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE accounts (id INT PRIMARY KEY, bal INT);").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO accounts VALUES (1, 100), (2, 200);").has_value());

    auto s1 = db.create_session();
    auto s2 = db.create_session();

    ASSERT_TRUE(s1->execute("BEGIN ISOLATION LEVEL REPEATABLE READ;").has_value());
    ASSERT_TRUE(s2->execute("BEGIN ISOLATION LEVEL REPEATABLE READ;").has_value());

    // S1 reads initial snapshot.
    auto r1 = s1->execute("SELECT bal FROM accounts WHERE id = 1;");
    ASSERT_TRUE(r1.has_value());
    ASSERT_EQ(r1->rows.size(), 1U);
    EXPECT_EQ(std::get<int64_t>(r1->rows[0][0]), 100);

    // S2 updates id=1 and commits.
    ASSERT_TRUE(s2->execute("UPDATE accounts SET bal = 999 WHERE id = 1;").has_value());
    ASSERT_TRUE(s2->execute("COMMIT;").has_value());

    // S1 must STILL see 100 under REPEATABLE READ snapshot isolation (both IndexScan & SeqScan).
    auto r1_again = s1->execute("SELECT bal FROM accounts WHERE id = 1;");
    ASSERT_TRUE(r1_again.has_value());
    ASSERT_EQ(r1_again->rows.size(), 1U);
    EXPECT_EQ(std::get<int64_t>(r1_again->rows[0][0]), 100);

    // S1 attempting to update id=1 must fail with SerializationFailure (first-committer-wins).
    auto conflict = s1->execute("UPDATE accounts SET bal = 500 WHERE id = 1;");
    ASSERT_FALSE(conflict.has_value());
    EXPECT_EQ(conflict.error().code, ErrorCode::SerializationFailure);
    ASSERT_TRUE(s1->execute("ROLLBACK;").has_value());

    // New session sees 999.
    auto r3 = db.execute("SELECT bal FROM accounts WHERE id = 1;");
    ASSERT_TRUE(r3.has_value());
    ASSERT_EQ(r3->rows.size(), 1U);
    EXPECT_EQ(std::get<int64_t>(r3->rows[0][0]), 999);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(MvccIntegration, ReadCommittedSeesCommittedChanges)
{
    const auto path = temp_db_path("read_committed");
    auto db_res = Database::open(path, Config{32, false});
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE items (id INT PRIMARY KEY, qty INT);").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO items VALUES (1, 10);").has_value());

    auto s1 = db.create_session();
    auto s2 = db.create_session();

    ASSERT_TRUE(s1->execute("BEGIN ISOLATION LEVEL READ COMMITTED;").has_value());
    ASSERT_TRUE(s2->execute("BEGIN ISOLATION LEVEL READ COMMITTED;").has_value());

    // S2 updates but hasn't committed yet -> S1 must see 10.
    ASSERT_TRUE(s2->execute("UPDATE items SET qty = 25 WHERE id = 1;").has_value());
    auto r1 = s1->execute("SELECT qty FROM items WHERE id = 1;");
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(std::get<int64_t>(r1->rows[0][0]), 10);

    // S2 commits -> S1's next statement in READ COMMITTED sees 25.
    ASSERT_TRUE(s2->execute("COMMIT;").has_value());
    auto r2 = s1->execute("SELECT qty FROM items WHERE id = 1;");
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(std::get<int64_t>(r2->rows[0][0]), 25);
    ASSERT_TRUE(s1->execute("COMMIT;").has_value());

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(MvccIntegration, SerializableWriteSkewDetectedBySSI)
{
    const auto path = temp_db_path("ssi_skew");
    auto db_res = Database::open(path, Config{32, false});
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE oncall (id INT PRIMARY KEY, active INT);").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO oncall VALUES (1, 1), (2, 1);").has_value());

    auto s1 = db.create_session();
    auto s2 = db.create_session();

    ASSERT_TRUE(s1->execute("BEGIN ISOLATION LEVEL SERIALIZABLE;").has_value());
    ASSERT_TRUE(s2->execute("BEGIN ISOLATION LEVEL SERIALIZABLE;").has_value());

    // Both read rows 1 and 2.
    ASSERT_TRUE(s1->execute("SELECT active FROM oncall WHERE id = 1;").has_value());
    ASSERT_TRUE(s1->execute("SELECT active FROM oncall WHERE id = 2;").has_value());
    ASSERT_TRUE(s2->execute("SELECT active FROM oncall WHERE id = 1;").has_value());
    ASSERT_TRUE(s2->execute("SELECT active FROM oncall WHERE id = 2;").has_value());

    // S1 writes row 1, S2 writes row 2 (classic write skew: S1 -rw-> S2 and S2 -rw-> S1).
    auto u1 = s1->execute("UPDATE oncall SET active = 0 WHERE id = 1;");
    auto u2 = s2->execute("UPDATE oncall SET active = 0 WHERE id = 2;");

    bool aborted_for_ssi = false;
    if (!u1.has_value() && u1.error().code == ErrorCode::SerializationFailure) {
        aborted_for_ssi = true;
    }
    if (!u2.has_value() && u2.error().code == ErrorCode::SerializationFailure) {
        aborted_for_ssi = true;
    }
    if (u1.has_value()) {
        auto c1 = s1->execute("COMMIT;");
        if (!c1.has_value() && c1.error().code == ErrorCode::SerializationFailure) {
            aborted_for_ssi = true;
        }
    }
    if (u2.has_value()) {
        auto c2 = s2->execute("COMMIT;");
        if (!c2.has_value() && c2.error().code == ErrorCode::SerializationFailure) {
            aborted_for_ssi = true;
        }
    }
    EXPECT_TRUE(aborted_for_ssi);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(MvccIntegration, SavepointsAndRollbackTo)
{
    const auto path = temp_db_path("savepoints");
    auto db_res = Database::open(path, Config{32, false});
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE log (id INT PRIMARY KEY, msg VARCHAR(64));").has_value());
    ASSERT_TRUE(db.execute("BEGIN;").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO log VALUES (1, 'first');").has_value());
    ASSERT_TRUE(db.execute("SAVEPOINT sp1;").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO log VALUES (2, 'second');").has_value());
    ASSERT_TRUE(db.execute("SAVEPOINT sp2;").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO log VALUES (3, 'third');").has_value());

    // Rollback to sp1 undoes row 2 and row 3 while keeping row 1.
    ASSERT_TRUE(db.execute("ROLLBACK TO SAVEPOINT sp1;").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO log VALUES (4, 'fourth');").has_value());
    ASSERT_TRUE(db.execute("RELEASE SAVEPOINT sp1;").has_value());
    ASSERT_TRUE(db.execute("COMMIT;").has_value());

    auto res = db.execute("SELECT id, msg FROM log ORDER BY id ASC;");
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->rows.size(), 2U);
    EXPECT_EQ(std::get<int64_t>(res->rows[0][0]), 1);
    EXPECT_EQ(std::get<int64_t>(res->rows[1][0]), 4);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(MvccIntegration, TwoPhaseCommitAndRecovery)
{
    const auto path = temp_db_path("2pc");
    {
        auto db_res = Database::open(path, Config{32, false});
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;

        ASSERT_TRUE(db.execute("CREATE TABLE kv (k INT PRIMARY KEY, v INT);").has_value());
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO kv VALUES (1, 100);").has_value());
        ASSERT_TRUE(db.execute("PREPARE TRANSACTION 'gid_commit';").has_value());

        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO kv VALUES (2, 200);").has_value());
        ASSERT_TRUE(db.execute("PREPARE TRANSACTION 'gid_abort';").has_value());

        // Simulate crash before resolving prepared transactions!
        db.simulate_crash();
    }

    // Reopen: prepared transactions must survive ARIES recovery and be resolvable.
    {
        auto db_res = Database::open(path, Config{32, false});
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;

        ASSERT_TRUE(db.execute("COMMIT PREPARED 'gid_commit';").has_value());
        ASSERT_TRUE(db.execute("ROLLBACK PREPARED 'gid_abort';").has_value());

        auto res = db.execute("SELECT k, v FROM kv ORDER BY k ASC;");
        ASSERT_TRUE(res.has_value());
        ASSERT_EQ(res->rows.size(), 1U);
        EXPECT_EQ(std::get<int64_t>(res->rows[0][0]), 1);
        EXPECT_EQ(std::get<int64_t>(res->rows[0][1]), 100);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(MvccIntegration, VacuumReclaimsDeadTuples)
{
    const auto path = temp_db_path("vacuum");
    auto db_res = Database::open(path, Config{32, false});
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE items (id INT PRIMARY KEY, val INT);").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO items VALUES (1, 10), (2, 20), (3, 30);").has_value());
    ASSERT_TRUE(db.execute("UPDATE items SET val = 100 WHERE id = 1;").has_value());
    ASSERT_TRUE(db.execute("DELETE FROM items WHERE id = 2;").has_value());

    // Now there are 2 dead versions (old version of id=1, deleted id=2).
    auto vac = db.execute("VACUUM items;");
    ASSERT_TRUE(vac.has_value());
    EXPECT_EQ(vac->affected_rows, 2U);

    // Second VACUUM should find 0 dead tuples.
    auto vac2 = db.execute("VACUUM;");
    ASSERT_TRUE(vac2.has_value());
    EXPECT_EQ(vac2->affected_rows, 0U);

    // Live rows remain intact.
    auto res = db.execute("SELECT id, val FROM items ORDER BY id ASC;");
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->rows.size(), 2U);
    EXPECT_EQ(std::get<int64_t>(res->rows[0][1]), 100);
    EXPECT_EQ(std::get<int64_t>(res->rows[1][1]), 30);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(MvccIntegration, ConcurrentSelectAndInsertAlongsideCatalogReload)
{
    const auto path = temp_db_path("concurrent_reload");
    auto db_res = Database::open(path, Config{64, false});
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE items (id INT PRIMARY KEY, val INT);").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO items VALUES (1, 10), (2, 20);").has_value());

    std::atomic<bool> stop{false};
    std::atomic<int> worker_errors{0};

    std::thread reader_writer([&]() {
        auto s = db.create_session();
        for (int i = 0; i < 60 && !stop.load(); ++i) {
            auto r = s->execute("SELECT id, val FROM items;");
            if (!r.has_value()) {
                ++worker_errors;
            }
            auto ins = s->execute("INSERT INTO items VALUES (" + std::to_string(100 + i) + ", " +
                                  std::to_string(i) + ");");
            if (!ins.has_value()) {
                ++worker_errors;
            }
        }
    });

    // Concurrently create a table and roll back repeatedly to trigger catalog_->reload().
    auto s_ddl = db.create_session();
    for (int i = 0; i < 20; ++i) {
        ASSERT_TRUE(s_ddl->execute("BEGIN;").has_value());
        ASSERT_TRUE(s_ddl->execute("CREATE TABLE tmp_t (id INT PRIMARY KEY);").has_value());
        ASSERT_TRUE(s_ddl->execute("ROLLBACK;").has_value());
    }
    stop.store(true);
    reader_writer.join();

    EXPECT_EQ(worker_errors.load(), 0);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(MvccIntegration, PreparedTxnSurvivesCheckpointAndRollbackUndoesWrites)
{
    const auto path = temp_db_path("2pc_checkpoint_rb");
    {
        auto db_res = Database::open(path, Config{32, false});
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;

        ASSERT_TRUE(db.execute("CREATE TABLE kv (k INT PRIMARY KEY, v INT);").has_value());
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO kv VALUES (1, 100);").has_value());
        ASSERT_TRUE(db.execute("PREPARE TRANSACTION 'tx1';").has_value());

        // Checkpoint must NOT truncate the WAL while 'tx1' is prepared.
        ASSERT_TRUE(db.checkpoint().has_value());

        // Simulate crash before resolving 'tx1'.
        db.simulate_crash();
    }

    {
        auto db_res = Database::open(path, Config{32, false});
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;

        // Rollback prepared must undo the recovered write_set and remove (1, 100).
        ASSERT_TRUE(db.execute("ROLLBACK PREPARED 'tx1';").has_value());

        auto res = db.execute("SELECT k, v FROM kv;");
        ASSERT_TRUE(res.has_value());
        EXPECT_TRUE(res->rows.empty());
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(MvccIntegration, BeginExplicitReadCommittedOverridesSerializableSession)
{
    const auto path = temp_db_path("begin_rc_override");
    auto db_res = Database::open(path, Config{32, false});
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE items (id INT PRIMARY KEY, qty INT);").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO items VALUES (1, 10);").has_value());

    auto s1 = db.create_session();
    auto s2 = db.create_session();

    ASSERT_TRUE(s1->execute("SET TRANSACTION ISOLATION LEVEL SERIALIZABLE;").has_value());
    ASSERT_TRUE(s1->execute("BEGIN ISOLATION LEVEL READ COMMITTED;").has_value());

    auto r1 = s1->execute("SELECT qty FROM items WHERE id = 1;");
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(std::get<int64_t>(r1->rows[0][0]), 10);

    // S2 updates and commits while S1 is open.
    ASSERT_TRUE(s2->execute("UPDATE items SET qty = 42 WHERE id = 1;").has_value());

    // Under READ COMMITTED, S1's next SELECT must see 42 (not stale 10 from SERIALIZABLE).
    auto r2 = s1->execute("SELECT qty FROM items WHERE id = 1;");
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(std::get<int64_t>(r2->rows[0][0]), 42);
    ASSERT_TRUE(s1->execute("COMMIT;").has_value());

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}


TEST(MvccIntegration, ParallelMultiSessionReadWriteWorkload)
{
    const auto path = temp_db_path("parallel_sessions");
    auto db_res = Database::open(path, Config{128, false});
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE metrics (id INT PRIMARY KEY, v INT NOT NULL);").has_value());
    ASSERT_TRUE(db.execute("CREATE INDEX idx_metrics_v ON metrics (v);").has_value());

    std::atomic<int> errors{0};
    std::vector<std::thread> workers;

    // 4 concurrent writer sessions inserting disjoint ID ranges.
    for (int w = 0; w < 4; ++w) {
        workers.emplace_back([&, w]() {
            auto sess = db.create_session();
            const int base = w * 40 + 1;
            for (int i = 0; i < 40; ++i) {
                const int id = base + i;
                auto res = sess->execute("INSERT INTO metrics VALUES (" + std::to_string(id) +
                                         ", " + std::to_string(id * 3) + ");");
                if (!res.has_value()) {
                    ++errors;
                    return;
                }
            }
        });
    }

    // 4 concurrent reader sessions running indexed + sequential reads simultaneously.
    for (int r = 0; r < 4; ++r) {
        workers.emplace_back([&, r]() {
            auto sess = db.create_session();
            for (int i = 0; i < 50; ++i) {
                auto q1 = sess->execute("SELECT id, v FROM metrics WHERE id = " +
                                        std::to_string(((i + r) % 40) + 1) + ";");
                auto q2 = sess->execute("SELECT id FROM metrics WHERE v >= 0;");
                if (!q1.has_value() || !q2.has_value()) {
                    ++errors;
                    return;
                }
            }
        });
    }

    for (auto& t : workers) {
        t.join();
    }
    EXPECT_EQ(errors.load(), 0);

    auto total = db.execute("SELECT id FROM metrics;");
    ASSERT_TRUE(total.has_value());
    EXPECT_EQ(total->rows.size(), 160U);

    db_res->reset();
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(MvccIntegration, ReadCommittedLockWaitUnblocksOnCommit)
{
    const auto path = temp_db_path("rc_lock_wait");
    auto db_res = Database::open(path, Config{64, false});
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE counters (id INT PRIMARY KEY, n INT);").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO counters VALUES (1, 10);").has_value());

    auto s1 = db.create_session();
    auto s2 = db.create_session();

    ASSERT_TRUE(s1->execute("BEGIN ISOLATION LEVEL READ COMMITTED;").has_value());
    ASSERT_TRUE(s1->execute("UPDATE counters SET n = 100 WHERE id = 1;").has_value());

    std::atomic<bool> s2_started{false};
    std::atomic<bool> s2_ok{false};
    std::thread t2([&]() {
        s2_started.store(true, std::memory_order_release);
        if (!s2->execute("BEGIN ISOLATION LEVEL READ COMMITTED;").has_value()) {
            return;
        }
        if (!s2->execute("UPDATE counters SET n = 200 WHERE id = 1;").has_value()) {
            return;
        }
        if (!s2->execute("COMMIT;").has_value()) {
            return;
        }
        s2_ok.store(true, std::memory_order_release);
    });

    while (!s2_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    // Give s2 time to block inside LockManager::lock() on tuple (id=1).
    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    // s1 must NOT be blocked by s2's lock wait; COMMIT releases X lock and unblocks s2.
    ASSERT_TRUE(s1->execute("COMMIT;").has_value());
    t2.join();
    EXPECT_TRUE(s2_ok.load(std::memory_order_acquire));

    auto res = db.execute("SELECT n FROM counters WHERE id = 1;");
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->rows.size(), 1U);
    EXPECT_EQ(std::get<int64_t>(res->rows[0][0]), 200);

    db_res->reset();
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(MvccIntegration, SharedReadOnlyOpenAllowsConcurrentReadersAndRejectsWrites)
{
    const auto path = temp_db_path("shared_readonly");
    {
        auto rw = Database::open(path, Config{32, true, false});
        ASSERT_TRUE(rw.has_value()) << rw.error().message;
        ASSERT_TRUE((*rw)->execute("CREATE TABLE docs (id INT PRIMARY KEY, body VARCHAR);").has_value());
        ASSERT_TRUE((*rw)->execute("INSERT INTO docs VALUES (1, 'hello'), (2, 'world');").has_value());
    }

    // Two concurrent read-only handles on the same .db file must both succeed.
    auto ro1 = Database::open(path, Config{32, true, true});
    ASSERT_TRUE(ro1.has_value()) << ro1.error().message;
    auto ro2 = Database::open(path, Config{32, true, true});
    ASSERT_TRUE(ro2.has_value()) << ro2.error().message;

    auto q1 = (*ro1)->execute("SELECT id, body FROM docs ORDER BY id ASC;");
    ASSERT_TRUE(q1.has_value()) << q1.error().message;
    ASSERT_EQ(q1->rows.size(), 2U);

    auto q2 = (*ro2)->execute("SELECT body FROM docs WHERE id = 2;");
    ASSERT_TRUE(q2.has_value()) << q2.error().message;
    ASSERT_EQ(q2->rows.size(), 1U);
    EXPECT_EQ(std::get<std::string>(q2->rows[0][0]), "world");

    // Writes must be rejected on read-only handles.
    auto w = (*ro1)->execute("INSERT INTO docs VALUES (3, 'nope');");
    ASSERT_FALSE(w.has_value());
    EXPECT_EQ(w.error().code, ErrorCode::PermissionDenied);

    ro1->reset();
    ro2->reset();
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}
