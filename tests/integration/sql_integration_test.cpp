#include <atomic>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinydb/database.hpp"
#include "tinydb/index/bplus_tree.hpp"
#include "tinydb/storage/slotted_page.hpp"

using namespace tinydb;

namespace {

std::filesystem::path temp_db_path(const std::string& name)
{
    auto p = std::filesystem::temp_directory_path() / ("tinydb_int_" + name + ".db");
    std::filesystem::remove(p);
    std::filesystem::remove(std::filesystem::path(p.string() + ".wal"));
    return p;
}

} // namespace

TEST(SqlIntegration, CrudExpressionsSortingLimitAndIndexScans)
{
    const auto path = temp_db_path("crud_idx");
    auto db_res = Database::open(path);
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto& db = **db_res;

    ASSERT_TRUE(db.execute(
        "CREATE TABLE employees ("
        "  id INT PRIMARY KEY,"
        "  name VARCHAR(64) NOT NULL,"
        "  dept VARCHAR(32),"
        "  salary DOUBLE,"
        "  active BOOL"
        ");").has_value());

    ASSERT_TRUE(db.execute(
        "INSERT INTO employees VALUES "
        "  (1, 'Alice', 'Engineering', 145000.5, true),"
        "  (2, 'Bob', 'Engineering', 120000.0, true),"
        "  (3, 'Charlie', 'Sales', 95000.0, false),"
        "  (4, 'Diana', 'Sales', 130000.0, true),"
        "  (5, 'Eve', NULL, 110000.0, true);").has_value());

    // Duplicate PK rejected cleanly
    auto dup = db.execute("INSERT INTO employees VALUES (1, 'Dup', 'HR', 50000.0, true);");
    ASSERT_FALSE(dup.has_value());
    EXPECT_EQ(dup.error().code, ErrorCode::ConstraintViolation);

    // NOT NULL violation rejected
    auto null_err = db.execute("INSERT INTO employees VALUES (6, NULL, 'HR', 50000.0, true);");
    ASSERT_FALSE(null_err.has_value());
    EXPECT_EQ(null_err.error().code, ErrorCode::ConstraintViolation);

    // Primary key point lookup automatically selects IndexScanExecutor
    auto pk_res = db.execute("SELECT name, salary FROM employees WHERE id = 4;");
    ASSERT_TRUE(pk_res.has_value()) << pk_res.error().message;
    EXPECT_TRUE(pk_res->used_index);
    ASSERT_EQ(pk_res->rows.size(), 1U);
    EXPECT_EQ(pk_res->rows[0][0], Value{std::string{"Diana"}});
    EXPECT_DOUBLE_EQ(std::get<double>(pk_res->rows[0][1]), 130000.0);

    // Create secondary index on salary and verify range scan uses index
    ASSERT_TRUE(db.execute("CREATE INDEX idx_salary ON employees (salary);").has_value());
    auto range_res = db.execute(
        "SELECT id, name, salary * 1.1 AS raised FROM employees "
        "WHERE salary >= 110000 AND salary <= 135000 AND active = true "
        "ORDER BY salary DESC LIMIT 2;");
    ASSERT_TRUE(range_res.has_value()) << range_res.error().message;
    EXPECT_TRUE(range_res->used_index);
    ASSERT_EQ(range_res->rows.size(), 2U);
    EXPECT_EQ(range_res->rows[0][1], Value{std::string{"Diana"}});
    EXPECT_EQ(range_res->rows[1][1], Value{std::string{"Bob"}});

    // IS NULL check
    auto null_rows = db.execute("SELECT name FROM employees WHERE dept IS NULL;");
    ASSERT_TRUE(null_rows.has_value());
    ASSERT_EQ(null_rows->rows.size(), 1U);
    EXPECT_EQ(null_rows->rows[0][0], Value{std::string{"Eve"}});

    // UPDATE with arithmetic expression and indexed column update
    auto upd = db.execute("UPDATE employees SET salary = salary + 10000 WHERE id = 2;");
    ASSERT_TRUE(upd.has_value()) << upd.error().message;
    EXPECT_EQ(upd->affected_rows, 1U);

    auto after_upd = db.execute("SELECT name FROM employees WHERE salary = 130000 ORDER BY name ASC;");
    ASSERT_TRUE(after_upd.has_value());
    EXPECT_TRUE(after_upd->used_index);
    ASSERT_EQ(after_upd->rows.size(), 2U);
    EXPECT_EQ(after_upd->rows[0][0], Value{std::string{"Bob"}});
    EXPECT_EQ(after_upd->rows[1][0], Value{std::string{"Diana"}});

    // DELETE removes from both heap and indexes
    auto del = db.execute("DELETE FROM employees WHERE active = false;");
    ASSERT_TRUE(del.has_value());
    EXPECT_EQ(del->affected_rows, 1U);

    auto all = db.execute("SELECT id FROM employees ORDER BY id ASC;");
    ASSERT_TRUE(all.has_value());
    ASSERT_EQ(all->rows.size(), 4U);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, ExplicitTransactionsRollbackAndPersistenceAcrossReopen)
{
    const auto path = temp_db_path("txn_persist");

    // Session 1: Create table, commit some rows, rollback another batch
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value());
        auto& db = **db_res;

        ASSERT_TRUE(db.execute("CREATE TABLE accounts (id INT PRIMARY KEY, balance INT NOT NULL);")
                        .has_value());
        ASSERT_TRUE(db.execute("CREATE INDEX idx_bal ON accounts (balance);").has_value());

        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO accounts VALUES (1, 1000), (2, 500);").has_value());
        ASSERT_TRUE(db.execute("COMMIT;").has_value());

        // Start a second transaction, mutate heavily, then ROLLBACK
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(db.execute("UPDATE accounts SET balance = balance - 300 WHERE id = 1;")
                        .has_value());
        ASSERT_TRUE(db.execute("UPDATE accounts SET balance = balance + 300 WHERE id = 2;")
                        .has_value());
        ASSERT_TRUE(db.execute("INSERT INTO accounts VALUES (3, 9999);").has_value());
        ASSERT_TRUE(db.execute("DELETE FROM accounts WHERE id = 2;").has_value());
        ASSERT_TRUE(db.execute("ROLLBACK;").has_value());

        auto check = db.execute("SELECT id, balance FROM accounts ORDER BY id ASC;");
        ASSERT_TRUE(check.has_value());
        ASSERT_EQ(check->rows.size(), 2U);
        EXPECT_EQ(check->rows[0][1], Value{int64_t{1000}});
        EXPECT_EQ(check->rows[1][1], Value{int64_t{500}});

        // Verify secondary index was also rolled back cleanly
        auto idx_check = db.execute("SELECT id FROM accounts WHERE balance = 9999;");
        ASSERT_TRUE(idx_check.has_value());
        EXPECT_TRUE(idx_check->used_index);
        EXPECT_TRUE(idx_check->rows.empty());
    }

    // Session 2: Reopen database from disk and verify everything persisted
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        auto res = db.execute("SELECT id, balance FROM accounts WHERE balance >= 500 ORDER BY id;");
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_TRUE(res->used_index);
        ASSERT_EQ(res->rows.size(), 2U);
        EXPECT_EQ(res->rows[0][0], Value{int64_t{1}});
        EXPECT_EQ(res->rows[0][1], Value{int64_t{1000}});
        EXPECT_EQ(res->rows[1][0], Value{int64_t{2}});
        EXPECT_EQ(res->rows[1][1], Value{int64_t{500}});

        ASSERT_TRUE(db.execute("DROP TABLE accounts;").has_value());
        EXPECT_TRUE(db.list_tables().empty());
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, MultiPageTableAndTupleRelocationOnUpdate)
{
    const auto path = temp_db_path("multipage");
    auto db_res = Database::open(path, Config{16, false});
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE notes (id INT PRIMARY KEY, body VARCHAR(512));").has_value());

    ASSERT_TRUE(db.execute("BEGIN;").has_value());
    for (int i = 1; i <= 120; ++i) {
        const std::string sql = "INSERT INTO notes VALUES (" + std::to_string(i) + ", '" +
                                std::string(120, static_cast<char>('a' + (i % 26))) + "');";
        ASSERT_TRUE(db.execute(sql).has_value());
    }
    ASSERT_TRUE(db.execute("COMMIT;").has_value());

    // Grow a tuple dramatically so SlottedPage cannot fit it in-place and relocates it
    const std::string big_body(1500, 'Z');
    ASSERT_TRUE(db.execute("UPDATE notes SET body = '" + big_body + "' WHERE id = 50;").has_value());

    auto res = db.execute("SELECT body FROM notes WHERE id = 50;");
    ASSERT_TRUE(res.has_value());
    EXPECT_TRUE(res->used_index);
    ASSERT_EQ(res->rows.size(), 1U);
    EXPECT_EQ(std::get<std::string>(res->rows[0][0]), big_body);

    auto count_res = db.execute("SELECT id FROM notes;");
    ASSERT_TRUE(count_res.has_value());
    EXPECT_EQ(count_res->rows.size(), 120U);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, ForwardedUpdatePreservesIndexRidAndFollowsMultiHop)
{
    const auto path = temp_db_path("forwarded_update");
    auto db_res = Database::open(path, Config{32, false});
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(
        db.execute("CREATE TABLE docs (id INT PRIMARY KEY, tag INT, body VARCHAR(4096));")
            .has_value());
    ASSERT_TRUE(db.execute("CREATE INDEX idx_docs_tag ON docs (tag);").has_value());

    // Fill page(s) so row id=10 cannot grow in-place when updated.
    ASSERT_TRUE(db.execute("BEGIN;").has_value());
    for (int i = 1; i <= 40; ++i) {
        const std::string sql = "INSERT INTO docs VALUES (" + std::to_string(i) + ", " +
                                std::to_string(i * 10) + ", '" + std::string(140, 'a') + "');";
        ASSERT_TRUE(db.execute(sql).has_value());
    }
    ASSERT_TRUE(db.execute("COMMIT;").has_value());

    // Record original RID in the primary key B+ Tree before relocation.
    auto schema = db.table_schema("docs");
    ASSERT_TRUE(schema.has_value());
    ASSERT_GE(schema->indexes.size(), 2U);
    index::BPlusTree pk_tree(db.buffer_pool(), schema->indexes[0].root_page_id,
                             schema->indexes[0].key_type, schema->indexes[0].is_unique);
    auto orig_rid = pk_tree.find(Value{int64_t{10}});
    ASSERT_TRUE(orig_rid.has_value() && orig_rid->has_value());

    // Relocate row id=10 to another page by growing its body.
    const std::string body_v1(1500, 'M');
    ASSERT_TRUE(
        db.execute("UPDATE docs SET body = '" + body_v1 + "' WHERE id = 10;").has_value());

    // Original RID in B+ Tree must be preserved and the old slot must be marked forwarded.
    auto after_rid = pk_tree.find(Value{int64_t{10}});
    ASSERT_TRUE(after_rid.has_value() && after_rid->has_value());
    EXPECT_EQ(**after_rid, **orig_rid);

    {
        auto guard = db.buffer_pool()->fetch_page_read((*orig_rid)->page_id);
        ASSERT_TRUE(guard.has_value());
        storage::ConstSlottedPage sp(guard->data());
        EXPECT_TRUE(sp.is_slot_forwarded((*orig_rid)->slot_id));
        auto fwd = sp.forwarded_rid((*orig_rid)->slot_id);
        ASSERT_TRUE(fwd.has_value());
        EXPECT_NE(fwd->page_id, (*orig_rid)->page_id);
    }

    // IndexScan on both PK and secondary index must follow the forwarding pointer.
    auto pk_res = db.execute("SELECT id, body FROM docs WHERE id = 10;");
    ASSERT_TRUE(pk_res.has_value());
    EXPECT_TRUE(pk_res->used_index);
    ASSERT_EQ(pk_res->rows.size(), 1U);
    EXPECT_EQ(std::get<std::string>(pk_res->rows[0][1]), body_v1);

    auto sec_res = db.execute("SELECT id, body FROM docs WHERE tag = 100;");
    ASSERT_TRUE(sec_res.has_value());
    EXPECT_TRUE(sec_res->used_index);
    ASSERT_EQ(sec_res->rows.size(), 1U);
    EXPECT_EQ(std::get<std::string>(sec_res->rows[0][1]), body_v1);

    // Fill the new page and grow row id=10 a second time to create a 2-hop forwarding chain.
    ASSERT_TRUE(
        db.execute("INSERT INTO docs VALUES (100, 1000, '" + std::string(2000, 'F') + "');")
            .has_value());
    const std::string body_v2(3000, 'N');
    ASSERT_TRUE(
        db.execute("UPDATE docs SET body = '" + body_v2 + "' WHERE id = 10;").has_value());

    auto hop2_res = db.execute("SELECT body FROM docs WHERE id = 10;");
    ASSERT_TRUE(hop2_res.has_value());
    EXPECT_TRUE(hop2_res->used_index);
    ASSERT_EQ(hop2_res->rows.size(), 1U);
    EXPECT_EQ(std::get<std::string>(hop2_res->rows[0][0]), body_v2);

    // Deleting the forwarded row must also clean up its preserved B+ Tree index entries.
    ASSERT_TRUE(db.execute("DELETE FROM docs WHERE id = 10;").has_value());
    auto gone_res = db.execute("SELECT id FROM docs WHERE id = 10;");
    ASSERT_TRUE(gone_res.has_value());
    EXPECT_TRUE(gone_res->rows.empty());
    ASSERT_TRUE(db.execute("INSERT INTO docs VALUES (10, 100, 're-inserted');").has_value());

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, IntegerOverflowReturnsInvalidArgument)
{
    const auto path = temp_db_path("int_overflow");
    auto db_res = Database::open(path);
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE nums (id INT PRIMARY KEY, val INT NOT NULL);").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO nums VALUES "
                           "  (1, 9223372036854775807),"
                           "  (2, -9223372036854775807 - 1);")
                    .has_value());

    // Overflowing expressions via SQL must fail with InvalidArgument instead of UB.
    for (const auto* sql : {
             "SELECT val + 1 FROM nums WHERE id = 1;",
             "SELECT val - 1 FROM nums WHERE id = 2;",
             "SELECT val * 2 FROM nums WHERE id = 1;",
             "SELECT -val FROM nums WHERE id = 2;",
             "SELECT val / -1 FROM nums WHERE id = 2;",
             "SELECT val % -1 FROM nums WHERE id = 2;",
         }) {
        auto res = db.execute(sql);
        ASSERT_FALSE(res.has_value()) << "Expected overflow for: " << sql;
        EXPECT_EQ(res.error().code, ErrorCode::InvalidArgument) << "Query: " << sql;
    }

    // Valid boundary expressions succeed.
    auto ok_add = db.execute("SELECT val + 0 FROM nums WHERE id = 1;");
    ASSERT_TRUE(ok_add.has_value()) << ok_add.error().message;
    ASSERT_EQ(ok_add->rows.size(), 1U);
    EXPECT_EQ(std::get<int64_t>(ok_add->rows[0][0]), 9223372036854775807LL);

    auto ok_neg = db.execute("SELECT -val FROM nums WHERE id = 1;");
    ASSERT_TRUE(ok_neg.has_value()) << ok_neg.error().message;
    ASSERT_EQ(ok_neg->rows.size(), 1U);
    EXPECT_EQ(std::get<int64_t>(ok_neg->rows[0][0]), -9223372036854775807LL);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, SecondOpenReturnsIOErrorWhileLocked)
{
    const auto path = temp_db_path("db_flock");
    auto db1 = Database::open(path);
    ASSERT_TRUE(db1.has_value()) << db1.error().message;

    auto db2 = Database::open(path);
    ASSERT_FALSE(db2.has_value());
    EXPECT_EQ(db2.error().code, ErrorCode::IOError);

    db1->reset();
    auto db3 = Database::open(path);
    ASSERT_TRUE(db3.has_value()) << db3.error().message;
    db3->reset();

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, ConcurrentDatabaseCallsAreSerialized)
{
    const auto path = temp_db_path("concurrent_db");
    auto db_res = Database::open(path, Config{64, false});
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE items (id INT PRIMARY KEY, val INT NOT NULL);").has_value());

    std::atomic<bool> failed{false};
    std::vector<std::thread> threads;

    // Two writer threads inserting disjoint ID ranges.
    for (int t = 0; t < 2; ++t) {
        threads.emplace_back([&, t]() {
            const int base = t * 25 + 1;
            for (int i = 0; i < 25; ++i) {
                const int id = base + i;
                auto res = db.execute("INSERT INTO items VALUES (" + std::to_string(id) + ", " +
                                      std::to_string(id * 10) + ");");
                if (!res) {
                    failed.store(true);
                    return;
                }
            }
        });
    }

    // Metadata/stats reader thread.
    threads.emplace_back([&]() {
        for (int i = 0; i < 30; ++i) {
            auto s = db.stats();
            auto tables = db.list_tables();
            auto schema = db.table_schema("items");
            if (s.table_count < 1 || tables.empty() || !schema.has_value()) {
                failed.store(true);
                return;
            }
        }
    });

    // Checkpoint and query reader thread.
    threads.emplace_back([&]() {
        for (int i = 0; i < 15; ++i) {
            if (!db.checkpoint()) {
                failed.store(true);
                return;
            }
            if (!db.execute("SELECT id, val FROM items WHERE id > 0;")) {
                failed.store(true);
                return;
            }
        }
    });

    for (auto& th : threads) {
        th.join();
    }
    ASSERT_FALSE(failed.load());

    auto final_res = db.execute("SELECT id FROM items;");
    ASSERT_TRUE(final_res.has_value()) << final_res.error().message;
    EXPECT_EQ(final_res->rows.size(), 50U);

    db_res->reset();
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}
