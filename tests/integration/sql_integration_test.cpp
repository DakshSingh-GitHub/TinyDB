#include <atomic>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include "tdb/database.hpp"
#include "tdb/index/bplus_tree.hpp"
#include "tdb/server/wire_server.hpp"
#include "tdb/storage/slotted_page.hpp"

using namespace tdb;

namespace {

std::filesystem::path temp_db_path(const std::string& name)
{
    auto p = std::filesystem::temp_directory_path() / ("tdb_int_" + name + ".db");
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

TEST(SqlIntegration, Phase3ExtendedDataTypesAndJsonExtract)
{
    const auto path = temp_db_path("phase3_types");
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        ASSERT_TRUE(db.execute(
                          "CREATE TABLE events ("
                          "id INT PRIMARY KEY, "
                          "payload BLOB, "
                          "created_at TIMESTAMP, "
                          "event_date DATE, "
                          "meta JSON);")
                        .has_value());

        auto ins = db.execute(
            "INSERT INTO events VALUES ("
            "1, X'deadbeef', '2026-05-15 14:30:00.123456', '2026-05-15', "
            "'{\"user\":{\"name\":\"alice\"},\"tags\":[\"db\",\"cpp\"]}');");
        ASSERT_TRUE(ins.has_value()) << ins.error().message;

        // Invalid JSON must be rejected.
        auto bad_json = db.execute(
            "INSERT INTO events VALUES (2, X'01', '2026-05-16 00:00:00', '2026-05-16', '{bad');");
        EXPECT_FALSE(bad_json.has_value());

        auto q = db.execute(
            "SELECT id, payload, created_at, event_date, meta, "
            "JSON_EXTRACT(meta, '$.user.name') AS uname, "
            "JSON_EXTRACT(meta, '$.tags[1]') AS tag1 "
            "FROM events WHERE event_date >= '2026-05-01';");
        ASSERT_TRUE(q.has_value()) << q.error().message;
        ASSERT_EQ(q->rows.size(), 1U);
        EXPECT_EQ(value_type(q->rows[0][1]), DataType::BLOB);
        EXPECT_EQ(value_to_string(q->rows[0][1]), "0xdeadbeef");
        EXPECT_EQ(value_type(q->rows[0][2]), DataType::TIMESTAMP);
        EXPECT_EQ(value_to_string(q->rows[0][2]), "2026-05-15 14:30:00.123456");
        EXPECT_EQ(value_type(q->rows[0][3]), DataType::DATE);
        EXPECT_EQ(value_to_string(q->rows[0][3]), "2026-05-15");
        EXPECT_EQ(value_type(q->rows[0][4]), DataType::JSON);
        EXPECT_EQ(std::get<std::string>(q->rows[0][5]), "alice");
        EXPECT_EQ(std::get<std::string>(q->rows[0][6]), "cpp");
    }

    // Reopen and verify binary persistence of all 4 new types.
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto q = (*db_res)->execute("SELECT payload, event_date, meta FROM events WHERE id = 1;");
        ASSERT_TRUE(q.has_value()) << q.error().message;
        ASSERT_EQ(q->rows.size(), 1U);
        EXPECT_EQ(value_to_string(q->rows[0][0]), "0xdeadbeef");
        EXPECT_EQ(value_to_string(q->rows[0][1]), "2026-05-15");
        EXPECT_EQ(value_type(q->rows[0][2]), DataType::JSON);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase3PreparedStatementsQMarkAndDollar)
{
    const auto path = temp_db_path("phase3_prepared");
    auto db_res = Database::open(path);
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto session = (*db_res)->create_session();

    ASSERT_TRUE(session->execute("CREATE TABLE users (id INT PRIMARY KEY, name VARCHAR);").has_value());

    auto prep_ins = session->prepare("INSERT INTO users VALUES (?, ?);");
    ASSERT_TRUE(prep_ins.has_value()) << prep_ins.error().message;
    EXPECT_EQ(prep_ins->param_count, 2U);

    std::vector<Value> p1{int64_t{10}, std::string{"Alice"}};
    std::vector<Value> p2{int64_t{20}, std::string{"Bob"}};
    ASSERT_TRUE(session->execute_prepared(prep_ins->id, p1).has_value());
    ASSERT_TRUE(session->execute_prepared(prep_ins->id, p2).has_value());

    auto prep_sel = session->prepare("SELECT name FROM users WHERE id = $1;");
    ASSERT_TRUE(prep_sel.has_value()) << prep_sel.error().message;
    EXPECT_EQ(prep_sel->param_count, 1U);

    std::vector<Value> qparam{int64_t{20}};
    auto sel_res = session->execute_prepared(prep_sel->id, qparam);
    ASSERT_TRUE(sel_res.has_value()) << sel_res.error().message;
    EXPECT_TRUE(sel_res->used_index);
    ASSERT_EQ(sel_res->rows.size(), 1U);
    EXPECT_EQ(std::get<std::string>(sel_res->rows[0][0]), "Bob");

    // Missing parameter returns error.
    std::vector<Value> empty_params;
    EXPECT_FALSE(session->execute_prepared(prep_sel->id, empty_params).has_value());

    ASSERT_TRUE(session->close_prepared(prep_ins->id).has_value());
    ASSERT_TRUE(session->close_prepared(prep_sel->id).has_value());
    EXPECT_FALSE(session->execute_prepared(prep_sel->id, qparam).has_value());

    session.reset();
    db_res->reset();
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase3JoinsAggregatesSubqueriesCtesAndExpressions)
{
    const auto path = temp_db_path("phase3_sql");
    auto db_res = Database::open(path);
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE depts (id INT PRIMARY KEY, name VARCHAR);").has_value());
    ASSERT_TRUE(db.execute(
                      "CREATE TABLE emps (id INT PRIMARY KEY, dept_id INT, name VARCHAR, salary INT);")
                    .has_value());
    ASSERT_TRUE(db.execute("INSERT INTO depts VALUES (1, 'Eng'), (2, 'Sales'), (3, 'HR');").has_value());
    ASSERT_TRUE(db.execute(
                      "INSERT INTO emps VALUES "
                      "(1, 1, 'Alice', 120), (2, 1, 'Bob', 100), (3, 2, 'Carol', 90), (4, 2, 'Dave', 90);")
                    .has_value());

    // Hash INNER JOIN + aliases + ORDER BY + LIMIT/OFFSET
    auto j1 = db.execute(
        "SELECT e.name, d.name AS dept FROM emps e INNER JOIN depts d ON e.dept_id = d.id "
        "ORDER BY e.salary DESC, e.id ASC LIMIT 2 OFFSET 1;");
    ASSERT_TRUE(j1.has_value()) << j1.error().message;
    ASSERT_EQ(j1->rows.size(), 2U);
    EXPECT_EQ(std::get<std::string>(j1->rows[0][0]), "Bob");
    EXPECT_EQ(std::get<std::string>(j1->rows[1][0]), "Carol");

    // LEFT JOIN preserves unmatched HR department
    auto j2 = db.execute(
        "SELECT d.name, e.name FROM depts d LEFT JOIN emps e ON d.id = e.dept_id "
        "WHERE e.id IS NULL;");
    ASSERT_TRUE(j2.has_value()) << j2.error().message;
    ASSERT_EQ(j2->rows.size(), 1U);
    EXPECT_EQ(std::get<std::string>(j2->rows[0][0]), "HR");
    EXPECT_TRUE(is_null(j2->rows[0][1]));

    // GROUP BY + HAVING + COUNT(DISTINCT) + SUM + AVG + ORDER BY aggregate
    auto agg = db.execute(
        "SELECT dept_id, COUNT(*) AS cnt, COUNT(DISTINCT salary) AS uniq_sal, "
        "SUM(salary) AS total, AVG(salary) AS avg_sal "
        "FROM emps GROUP BY dept_id HAVING SUM(salary) >= 180 ORDER BY total DESC;");
    ASSERT_TRUE(agg.has_value()) << agg.error().message;
    ASSERT_EQ(agg->rows.size(), 2U);
    EXPECT_EQ(std::get<int64_t>(agg->rows[0][0]), 1);
    EXPECT_EQ(std::get<int64_t>(agg->rows[0][1]), 2);
    EXPECT_EQ(std::get<int64_t>(agg->rows[0][2]), 2);
    EXPECT_EQ(std::get<int64_t>(agg->rows[0][3]), 220);
    EXPECT_DOUBLE_EQ(std::get<double>(agg->rows[0][4]), 110.0);
    EXPECT_EQ(std::get<int64_t>(agg->rows[1][2]), 1); // Carol & Dave both 90

    // SELECT DISTINCT
    auto dist = db.execute("SELECT DISTINCT salary FROM emps ORDER BY salary ASC;");
    ASSERT_TRUE(dist.has_value()) << dist.error().message;
    ASSERT_EQ(dist->rows.size(), 3U);

    // Core expressions: LIKE, ILIKE, IN, BETWEEN, CASE WHEN, COALESCE, CAST, scalar funcs, ||
    auto expr_q = db.execute(
        "SELECT UPPER(name) || ':' || CAST(salary AS VARCHAR) AS label, "
        "CASE WHEN salary >= 110 THEN 'high' ELSE 'std' END AS tier, "
        "COALESCE(NULL, 'ok') AS defv "
        "FROM emps WHERE name ILIKE 'a%' OR salary BETWEEN 95 AND 105 "
        "ORDER BY id ASC;");
    ASSERT_TRUE(expr_q.has_value()) << expr_q.error().message;
    ASSERT_EQ(expr_q->rows.size(), 2U);
    EXPECT_EQ(std::get<std::string>(expr_q->rows[0][0]), "ALICE:120");
    EXPECT_EQ(std::get<std::string>(expr_q->rows[0][1]), "high");
    EXPECT_EQ(std::get<std::string>(expr_q->rows[0][2]), "ok");
    EXPECT_EQ(std::get<std::string>(expr_q->rows[1][0]), "BOB:100");
    EXPECT_EQ(std::get<std::string>(expr_q->rows[1][1]), "std");

    // WITH CTE + IN subquery + EXISTS + scalar subquery
    auto cte_q = db.execute(
        "WITH high_earners AS (SELECT id, dept_id, salary FROM emps WHERE salary >= 100) "
        "SELECT name FROM depts "
        "WHERE id IN (SELECT dept_id FROM high_earners) "
        "AND EXISTS (SELECT 1 FROM high_earners WHERE salary = (SELECT MAX(salary) FROM emps));");
    ASSERT_TRUE(cte_q.has_value()) << cte_q.error().message;
    ASSERT_EQ(cte_q->rows.size(), 1U);
    EXPECT_EQ(std::get<std::string>(cte_q->rows[0][0]), "Eng");

    db_res->reset();
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase3AlterTableCompositeKeysConstraintsUpsertReturning)
{
    const auto path = temp_db_path("phase3_ddl");
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        // Composite PRIMARY KEY + DEFAULT + CHECK
        ASSERT_TRUE(db.execute(
                          "CREATE TABLE memberships ("
                          "org_id INT NOT NULL, "
                          "user_id INT NOT NULL, "
                          "role VARCHAR DEFAULT 'member', "
                          "score INT DEFAULT 10 CHECK (score >= 0), "
                          "PRIMARY KEY (org_id, user_id));")
                        .has_value());

        // DEFAULT applied + RETURNING
        auto ins1 = db.execute(
            "INSERT INTO memberships (org_id, user_id) VALUES (1, 100) RETURNING org_id, role, score;");
        ASSERT_TRUE(ins1.has_value()) << ins1.error().message;
        ASSERT_EQ(ins1->rows.size(), 1U);
        EXPECT_EQ(std::get<std::string>(ins1->rows[0][1]), "member");
        EXPECT_EQ(std::get<int64_t>(ins1->rows[0][2]), 10);

        // Composite PK allows same org_id with different user_id, rejects duplicate pair.
        ASSERT_TRUE(db.execute("INSERT INTO memberships (org_id, user_id) VALUES (1, 101);").has_value());
        EXPECT_FALSE(db.execute("INSERT INTO memberships (org_id, user_id) VALUES (1, 100);").has_value());

        // CHECK constraint rejects negative score.
        auto bad_chk = db.execute("INSERT INTO memberships VALUES (1, 102, 'admin', -5);");
        ASSERT_FALSE(bad_chk.has_value());
        EXPECT_EQ(bad_chk.error().code, ErrorCode::ConstraintViolation);

        // ON CONFLICT DO NOTHING
        auto dn = db.execute(
            "INSERT INTO memberships VALUES (1, 100, 'ignored', 99) ON CONFLICT DO NOTHING;");
        ASSERT_TRUE(dn.has_value()) << dn.error().message;
        EXPECT_EQ(dn->affected_rows, 0U);

        // ON CONFLICT DO UPDATE SET ... EXCLUDED + RETURNING
        auto du = db.execute(
            "INSERT INTO memberships VALUES (1, 100, 'admin', 50) "
            "ON CONFLICT (org_id, user_id) DO UPDATE SET role = EXCLUDED.role, score = EXCLUDED.score "
            "RETURNING role, score;");
        ASSERT_TRUE(du.has_value()) << du.error().message;
        ASSERT_EQ(du->rows.size(), 1U);
        EXPECT_EQ(std::get<std::string>(du->rows[0][0]), "admin");
        EXPECT_EQ(std::get<int64_t>(du->rows[0][1]), 50);

        // FOREIGN KEY with ON DELETE CASCADE
        ASSERT_TRUE(db.execute("CREATE TABLE parents (id INT PRIMARY KEY, name VARCHAR);").has_value());
        ASSERT_TRUE(db.execute(
                          "CREATE TABLE children ("
                          "id INT PRIMARY KEY, "
                          "parent_id INT REFERENCES parents(id) ON DELETE CASCADE);")
                        .has_value());
        ASSERT_TRUE(db.execute("INSERT INTO parents VALUES (1, 'P1');").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO children VALUES (10, 1);").has_value());
        // Violating FK on insert
        auto bad_fk = db.execute("INSERT INTO children VALUES (11, 999);");
        ASSERT_FALSE(bad_fk.has_value());
        EXPECT_EQ(bad_fk.error().code, ErrorCode::ConstraintViolation);
        // Deleting parent cascades to child + RETURNING
        auto del_p = db.execute("DELETE FROM parents WHERE id = 1 RETURNING id, name;");
        ASSERT_TRUE(del_p.has_value()) << del_p.error().message;
        ASSERT_EQ(del_p->rows.size(), 1U);
        auto rem_c = db.execute("SELECT COUNT(*) FROM children;");
        ASSERT_TRUE(rem_c.has_value());
        EXPECT_EQ(std::get<int64_t>(rem_c->rows[0][0]), 0);

        // ALTER TABLE: ADD COLUMN, RENAME COLUMN, DROP COLUMN, RENAME TABLE, DROP INDEX
        ASSERT_TRUE(db.execute("CREATE INDEX idx_score ON memberships (score);").has_value());
        ASSERT_TRUE(db.execute("DROP INDEX idx_score;").has_value());
        ASSERT_TRUE(db.execute("ALTER TABLE memberships ADD COLUMN active BOOL DEFAULT true;").has_value());
        ASSERT_TRUE(db.execute("ALTER TABLE memberships RENAME COLUMN role TO member_role;").has_value());
        ASSERT_TRUE(db.execute("ALTER TABLE memberships DROP COLUMN score;").has_value());
        ASSERT_TRUE(db.execute("ALTER TABLE memberships RENAME TO org_members;").has_value());

        auto after_alter = db.execute(
            "SELECT org_id, user_id, member_role, active FROM org_members WHERE user_id = 100;");
        ASSERT_TRUE(after_alter.has_value()) << after_alter.error().message;
        ASSERT_EQ(after_alter->rows.size(), 1U);
        EXPECT_EQ(std::get<std::string>(after_alter->rows[0][2]), "admin");
        EXPECT_TRUE(std::get<bool>(after_alter->rows[0][3]));
    }

    // Reopen and verify v3 catalog metadata (defaults, composite PK, altered schema) persisted!
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto q = (*db_res)->execute("SELECT org_id, user_id, member_role, active FROM org_members;");
        ASSERT_TRUE(q.has_value()) << q.error().message;
        EXPECT_EQ(q->rows.size(), 2U);
        // Composite PK still enforced after reopen!
        EXPECT_FALSE(
            (*db_res)->execute("INSERT INTO org_members (org_id, user_id) VALUES (1, 100);").has_value());
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegrationTest, Phase4AnalyzeStatsAndHistograms)
{
    const auto path = temp_db_path("phase4_analyze");
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;

        ASSERT_TRUE(db.execute(
                          "CREATE TABLE metrics (id INT PRIMARY KEY, grp INT, note VARCHAR, "
                          "meta JSON);")
                        .has_value());
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        for (int i = 1; i <= 200; ++i) {
            const std::string sql =
                "INSERT INTO metrics VALUES (" + std::to_string(i) + ", " +
                std::to_string(i % 5) + ", " +
                ((i % 10 == 0) ? "NULL" : ("'n" + std::to_string(i) + "'")) +
                ", '{\"k\":1}');";
            ASSERT_TRUE(db.execute(sql).has_value());
        }
        ASSERT_TRUE(db.execute("COMMIT;").has_value());

        auto an = db.execute("ANALYZE metrics;");
        ASSERT_TRUE(an.has_value()) << an.error().message;
        EXPECT_EQ(an->affected_rows, 1U);

        // Non-admin viewer cannot run ANALYZE.
        auto viewer = db.create_session();
        AuthPrincipal vp{};
        vp.username = "bob";
        vp.role = UserRole::Viewer;
        viewer->set_principal(vp);
        auto denied = viewer->execute("ANALYZE metrics;");
        ASSERT_FALSE(denied.has_value());
        EXPECT_EQ(denied.error().code, ErrorCode::PermissionDenied);

        // Verify EXPLAIN reflects analyzed row count and IndexOnlyScan on covering lookup.
        auto ex_cov = db.explain("SELECT id FROM metrics WHERE id = 42;");
        ASSERT_TRUE(ex_cov.has_value()) << ex_cov.error().message;
        EXPECT_NE(ex_cov->find("IndexOnlyScan"), std::string::npos) << *ex_cov;
        EXPECT_NE(ex_cov->find("cost="), std::string::npos) << *ex_cov;

        // Verify unselective range chooses SeqScan after ANALYZE.
        auto ex_wide = db.explain("SELECT id, note FROM metrics WHERE id > 0;");
        ASSERT_TRUE(ex_wide.has_value()) << ex_wide.error().message;
        EXPECT_NE(ex_wide->find("SeqScan"), std::string::npos) << *ex_wide;

        // Aborted ANALYZE must not crash or corrupt stats.
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        ASSERT_TRUE(db.execute("ANALYZE;").has_value());
        ASSERT_TRUE(db.execute("ROLLBACK;").has_value());
    }

    // Reopen and verify stats loaded from __tdb_stats.
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto ex = (*db_res)->explain("SELECT id FROM metrics WHERE id = 10;");
        ASSERT_TRUE(ex.has_value()) << ex.error().message;
        EXPECT_NE(ex->find("IndexOnlyScan"), std::string::npos) << *ex;
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegrationTest, Phase4IndexOrderLimitPushdown)
{
    const auto path = temp_db_path("phase4_idx_order");
    auto db_res = Database::open(path);
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto& db = **db_res;

    ASSERT_TRUE(
        db.execute("CREATE TABLE logs (id INT PRIMARY KEY, score INT, msg VARCHAR);").has_value());
    ASSERT_TRUE(db.execute("CREATE INDEX idx_logs_score ON logs (score);").has_value());
    ASSERT_TRUE(db.execute("BEGIN;").has_value());
    const std::string wide_msg(300, 'm');
    for (int i = 1; i <= 250; ++i) {
        ASSERT_TRUE(db.execute("INSERT INTO logs VALUES (" + std::to_string(i) + ", " +
                               (i % 25 == 0 ? std::string("NULL") : std::to_string(i * 10)) +
                               ", '" + wide_msg + std::to_string(i) + "');")
                        .has_value());
    }
    ASSERT_TRUE(db.execute("COMMIT;").has_value());
    ASSERT_TRUE(db.execute("ANALYZE logs;").has_value());

    // Descending ORDER BY id LIMIT 5 uses IndexScan DESC without Sort.
    auto ex = db.explain("SELECT id, msg FROM logs ORDER BY id DESC LIMIT 5;");
    ASSERT_TRUE(ex.has_value()) << ex.error().message;
    EXPECT_NE(ex->find("DESC"), std::string::npos) << *ex;
    EXPECT_EQ(ex->find("Sort ->"), std::string::npos) << *ex;

    auto top5 = db.execute("SELECT id, msg FROM logs ORDER BY id DESC LIMIT 5;");
    ASSERT_TRUE(top5.has_value()) << top5.error().message;
    ASSERT_EQ(top5->rows.size(), 5U);
    EXPECT_EQ(std::get<int64_t>(top5->rows[0][0]), 250);
    EXPECT_EQ(std::get<int64_t>(top5->rows[4][0]), 246);

    // Nullable column ORDER BY must NOT drop NULL rows!
    auto score_asc = db.execute("SELECT id, score FROM logs ORDER BY score ASC LIMIT 12;");
    ASSERT_TRUE(score_asc.has_value()) << score_asc.error().message;
    ASSERT_EQ(score_asc->rows.size(), 12U);
    int null_rows = 0;
    for (const auto& r : score_asc->rows) {
        if (is_null(r[1])) ++null_rows;
    }
    EXPECT_EQ(null_rows, 10);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegrationTest, Phase4DpJoinOrderingAndExplain)
{
    const auto path = temp_db_path("phase4_dp_join");
    auto db_res = Database::open(path);
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE big_t (id INT PRIMARY KEY, s_id INT, v INT);").has_value());
    ASSERT_TRUE(db.execute("CREATE TABLE small_t (id INT PRIMARY KEY, m_id INT);").has_value());
    ASSERT_TRUE(db.execute("CREATE TABLE mid_t (id INT PRIMARY KEY, tag VARCHAR);").has_value());

    ASSERT_TRUE(db.execute("BEGIN;").has_value());
    for (int i = 1; i <= 5; ++i) {
        ASSERT_TRUE(db.execute("INSERT INTO mid_t VALUES (" + std::to_string(i) + ", 't" +
                               std::to_string(i) + "');")
                        .has_value());
    }
    for (int i = 1; i <= 3; ++i) {
        ASSERT_TRUE(db.execute("INSERT INTO small_t VALUES (" + std::to_string(i) + ", " +
                               std::to_string(i) + ");")
                        .has_value());
    }
    for (int i = 1; i <= 60; ++i) {
        ASSERT_TRUE(db.execute("INSERT INTO big_t VALUES (" + std::to_string(i) + ", " +
                               std::to_string((i % 3) + 1) + ", " + std::to_string(i * 2) + ");")
                        .has_value());
    }
    ASSERT_TRUE(db.execute("COMMIT;").has_value());
    ASSERT_TRUE(db.execute("ANALYZE;").has_value());

    const std::string sql =
        "SELECT big_t.id, mid_t.tag "
        "FROM big_t "
        "INNER JOIN small_t ON big_t.s_id = small_t.id "
        "INNER JOIN mid_t ON small_t.m_id = mid_t.id;";
    auto res = db.execute(sql);
    ASSERT_TRUE(res.has_value()) << res.error().message;
    EXPECT_EQ(res->rows.size(), 60U);

    auto ex = db.explain(sql);
    ASSERT_TRUE(ex.has_value()) << ex.error().message;
    EXPECT_NE(ex->find("HashJoin"), std::string::npos) << *ex;
    EXPECT_NE(ex->find("rows="), std::string::npos) << *ex;
    EXPECT_NE(ex->find("cost="), std::string::npos) << *ex;

    // LEFT JOIN barrier must preserve unmatched left rows.
    ASSERT_TRUE(db.execute("INSERT INTO mid_t VALUES (99, 'orphan');").has_value());
    auto left_j = db.execute(
        "SELECT mid_t.id, small_t.id FROM mid_t "
        "LEFT JOIN small_t ON mid_t.id = small_t.m_id "
        "WHERE mid_t.id = 99;");
    ASSERT_TRUE(left_j.has_value()) << left_j.error().message;
    ASSERT_EQ(left_j->rows.size(), 1U);
    EXPECT_TRUE(is_null(left_j->rows[0][1]));

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegrationTest, Phase4ExternalMergeSortSpillsAndCleansUpTempFiles)
{
    const auto path = temp_db_path("phase4_ext_sort");
    const auto tmp_dir = path.parent_path() / ("sort_tmp_" + path.stem().string());
    std::filesystem::create_directories(tmp_dir);

    Config cfg{};
    cfg.work_mem_bytes = 8192;
    cfg.temp_dir = tmp_dir;

    auto db_res = Database::open(path, cfg);
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto& db = **db_res;

    ASSERT_TRUE(
        db.execute("CREATE TABLE sort_items (id INT PRIMARY KEY, k INT, payload VARCHAR);")
            .has_value());
    ASSERT_TRUE(db.execute("BEGIN;").has_value());
    const std::string pad(64, 'x');
    for (int i = 1; i <= 500; ++i) {
        const int key = (i * 37) % 500;
        ASSERT_TRUE(db.execute("INSERT INTO sort_items VALUES (" + std::to_string(i) + ", " +
                               std::to_string(key) + ", '" + pad + std::to_string(i) + "');")
                        .has_value());
    }
    ASSERT_TRUE(db.execute("COMMIT;").has_value());

    auto sorted = db.execute("SELECT k, id FROM sort_items ORDER BY k ASC, id ASC;");
    ASSERT_TRUE(sorted.has_value()) << sorted.error().message;
    ASSERT_EQ(sorted->rows.size(), 500U);
    for (std::size_t i = 0; i < sorted->rows.size(); ++i) {
        EXPECT_EQ(std::get<int64_t>(sorted->rows[i][0]), static_cast<int64_t>(i));
    }

    // Early LIMIT termination must also clean up temp run files.
    auto top3 = db.execute("SELECT k FROM sort_items ORDER BY k DESC LIMIT 3;");
    ASSERT_TRUE(top3.has_value()) << top3.error().message;
    ASSERT_EQ(top3->rows.size(), 3U);
    EXPECT_EQ(std::get<int64_t>(top3->rows[0][0]), 499);

    int leftover = 0;
    for (const auto& entry : std::filesystem::directory_iterator(tmp_dir)) {
        if (entry.path().extension() == ".tmp") {
            ++leftover;
        }
    }
    EXPECT_EQ(leftover, 0);

    std::filesystem::remove_all(tmp_dir);
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegrationTest, Phase4StreamingCursorLifecycleAndInvalidation)
{
    const auto path = temp_db_path("phase4_cursor");
    auto db_res = Database::open(path);
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto& db = **db_res;

    ASSERT_TRUE(db.execute("CREATE TABLE stream_t (id INT PRIMARY KEY, body VARCHAR);").has_value());
    ASSERT_TRUE(db.execute("BEGIN;").has_value());
    for (int i = 1; i <= 120; ++i) {
        ASSERT_TRUE(db.execute("INSERT INTO stream_t VALUES (" + std::to_string(i) + ", 'row_" +
                               std::to_string(i) + "');")
                        .has_value());
    }
    ASSERT_TRUE(db.execute("COMMIT;").has_value());

    auto sess = db.create_session();

    // 0-row cursor auto-closes cleanly.
    auto empty_cur = sess->open_cursor("SELECT id FROM stream_t WHERE id < 0;", 10);
    ASSERT_TRUE(empty_cur.has_value()) << empty_cur.error().message;
    EXPECT_EQ(empty_cur->cursor_id, 0U);
    EXPECT_FALSE(empty_cur->initial_batch.has_more);
    EXPECT_TRUE(empty_cur->initial_batch.rows.empty());

    // Multi-batch streaming fetch.
    auto cur = sess->open_cursor("SELECT id, body FROM stream_t ORDER BY id ASC;", 25);
    ASSERT_TRUE(cur.has_value()) << cur.error().message;
    std::size_t total = cur->initial_batch.rows.size();
    bool has_more = cur->initial_batch.has_more;
    uint64_t cid = cur->cursor_id;
    EXPECT_TRUE(has_more);
    while (has_more) {
        auto b = sess->fetch_cursor(cid, 25);
        ASSERT_TRUE(b.has_value()) << b.error().message;
        total += b->rows.size();
        has_more = b->has_more;
    }
    EXPECT_EQ(total, 120U);

    // Concurrent DDL invalidates open cursor on next fetch.
    auto cur2 = sess->open_cursor("SELECT id FROM stream_t ORDER BY id ASC;", 10);
    ASSERT_TRUE(cur2.has_value());
    ASSERT_TRUE(cur2->initial_batch.has_more);
    ASSERT_TRUE(db.execute("CREATE TABLE unrelated_ddl (x INT);").has_value());
    auto invalidated = sess->fetch_cursor(cur2->cursor_id, 10);
    ASSERT_FALSE(invalidated.has_value());
    EXPECT_EQ(invalidated.error().code, ErrorCode::TxAborted);

    // Prepared cursor survives close_prepared().
    auto ps = sess->prepare("SELECT id FROM stream_t WHERE id >= ? ORDER BY id ASC;");
    ASSERT_TRUE(ps.has_value());
    std::vector<Value> params = {Value{int64_t{100}}};
    auto pcur = sess->open_cursor_prepared(ps->id, params, 5);
    ASSERT_TRUE(pcur.has_value()) << pcur.error().message;
    ASSERT_TRUE(sess->close_prepared(ps->id).has_value());
    std::size_t ptotal = pcur->initial_batch.rows.size();
    bool pmore = pcur->initial_batch.has_more;
    while (pmore) {
        auto b = sess->fetch_cursor(pcur->cursor_id, 5);
        ASSERT_TRUE(b.has_value()) << b.error().message;
        ptotal += b->rows.size();
        pmore = b->has_more;
    }
    EXPECT_EQ(ptotal, 21U);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

#if !defined(_WIN32)
TEST(SqlIntegration, Phase6NativeWireServerServesConcurrentClients)
{
    const auto path = temp_db_path("phase6_wire_server");
    auto db_res = Database::open(path);
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto shared_db = std::shared_ptr<Database>(std::move(*db_res));
    ASSERT_TRUE(shared_db->execute("CREATE TABLE srv_t (id INT PRIMARY KEY, v VARCHAR);").has_value());
    for (int i = 1; i <= 50; ++i) {
        ASSERT_TRUE(shared_db->execute("INSERT INTO srv_t VALUES (" + std::to_string(i) + ", 'val_" +
                                       std::to_string(i) + "');")
                        .has_value());
    }

    server::WireServerConfig cfg{};
    cfg.host = "127.0.0.1";
    cfg.port = 0; // ephemeral
    cfg.max_connections = 16;
    server::WireServer srv(shared_db, cfg);
    ASSERT_TRUE(srv.start().has_value());
    const uint16_t port = srv.bound_port();
    ASSERT_GT(port, 0u);

    auto connect_loopback = [port]() -> int {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            return -1;
        }
        return fd;
    };

    auto put_u32_be = [](std::vector<uint8_t>& b, uint32_t v) {
        b.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
        b.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
        b.push_back(static_cast<uint8_t>(v & 0xffu));
    };
    auto put_i64_be = [](std::vector<uint8_t>& b, int64_t v) {
        const auto u = static_cast<uint64_t>(v);
        for (int i = 7; i >= 0; --i) {
            b.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xffu));
        }
    };
    auto read_i32_be = [](const uint8_t* p) -> int32_t {
        return static_cast<int32_t>((static_cast<uint32_t>(p[0]) << 24) |
                                    (static_cast<uint32_t>(p[1]) << 16) |
                                    (static_cast<uint32_t>(p[2]) << 8) |
                                    static_cast<uint32_t>(p[3]));
    };
    auto read_i64_be = [](const uint8_t* p) -> int64_t {
        uint64_t u = 0;
        for (int i = 0; i < 8; ++i) u = (u << 8) | p[i];
        return static_cast<int64_t>(u);
    };
    auto write_all = [](int fd, const uint8_t* p, std::size_t n) -> bool {
        std::size_t sent = 0;
        while (sent < n) {
            ssize_t r = ::send(fd, p + sent, n - sent, 0);
            if (r <= 0) return false;
            sent += static_cast<std::size_t>(r);
        }
        return true;
    };
    auto read_all = [](int fd, uint8_t* p, std::size_t n) -> bool {
        std::size_t got = 0;
        while (got < n) {
            ssize_t r = ::recv(fd, p + got, n - got, 0);
            if (r <= 0) return false;
            got += static_cast<std::size_t>(r);
        }
        return true;
    };
    auto rpc = [&](int fd, uint8_t op, const std::vector<uint8_t>& payload,
                   uint8_t& resp_op, std::vector<uint8_t>& resp_payload) -> bool {
        std::vector<uint8_t> frame = {0x54, 0x01, op};
        put_u32_be(frame, static_cast<uint32_t>(payload.size()));
        frame.insert(frame.end(), payload.begin(), payload.end());
        if (!write_all(fd, frame.data(), frame.size())) return false;
        std::array<uint8_t, 7> hdr{};
        if (!read_all(fd, hdr.data(), hdr.size())) return false;
        if (hdr[0] != 0x54 || hdr[1] != 0x01) return false;
        resp_op = hdr[2];
        const auto rlen = static_cast<uint32_t>(read_i32_be(hdr.data() + 3));
        resp_payload.resize(rlen);
        return rlen == 0 || read_all(fd, resp_payload.data(), rlen);
    };

    // Exercise PING, QUERY, PREPARE_STMT/EXEC_PREPARED/CLOSE_STMT, QUERY_STREAM/FETCH_BATCH, CLOSE
    // across 4 concurrent clients.
    std::atomic<int> passed{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t]() {
            int fd = connect_loopback();
            if (fd < 0) return;
            uint8_t rop = 0;
            std::vector<uint8_t> rp;

            // PING
            if (!rpc(fd, 0x01, {}, rop, rp) || rop != 0x81) { ::close(fd); return; }

            // QUERY
            std::string sql = "SELECT id, v FROM srv_t WHERE id = " + std::to_string(t + 1) + ";";
            std::vector<uint8_t> qbuf;
            put_u32_be(qbuf, static_cast<uint32_t>(sql.size()));
            qbuf.insert(qbuf.end(), sql.begin(), sql.end());
            if (!rpc(fd, 0x02, qbuf, rop, rp) || rop != 0x82) { ::close(fd); return; }

            // PREPARE_STMT
            std::string psql = "SELECT id FROM srv_t WHERE id = ?;";
            std::vector<uint8_t> pbuf;
            put_u32_be(pbuf, static_cast<uint32_t>(psql.size()));
            pbuf.insert(pbuf.end(), psql.begin(), psql.end());
            if (!rpc(fd, 0x0E, pbuf, rop, rp) || rop != 0x89 || rp.size() != 12) { ::close(fd); return; }
            const int64_t stmt_id = read_i64_be(rp.data());

            // EXEC_PREPARED
            std::vector<uint8_t> ebuf;
            put_i64_be(ebuf, stmt_id);
            put_u32_be(ebuf, 1);
            ebuf.push_back(1); // INT64 tag
            put_i64_be(ebuf, 10 + t);
            if (!rpc(fd, 0x0F, ebuf, rop, rp) || rop != 0x82) { ::close(fd); return; }

            // CLOSE_STMT
            std::vector<uint8_t> csbuf;
            put_i64_be(csbuf, stmt_id);
            if (!rpc(fd, 0x10, csbuf, rop, rp) || rop != 0x8A) { ::close(fd); return; }

            // QUERY_STREAM + FETCH_BATCH
            std::string ssql = "SELECT id FROM srv_t ORDER BY id ASC;";
            std::vector<uint8_t> sbuf;
            put_u32_be(sbuf, static_cast<uint32_t>(ssql.size()));
            sbuf.insert(sbuf.end(), ssql.begin(), ssql.end());
            put_u32_be(sbuf, 15);
            if (!rpc(fd, 0x11, sbuf, rop, rp) || rop != 0x8B) { ::close(fd); return; }
            const int64_t cid = read_i64_be(rp.data());
            bool has_more = (rp[17] != 0);
            int batches = 1;
            while (has_more) {
                std::vector<uint8_t> fbuf;
                put_i64_be(fbuf, cid);
                put_u32_be(fbuf, 15);
                if (!rpc(fd, 0x12, fbuf, rop, rp) || rop != 0x8C) { ::close(fd); return; }
                has_more = (rp[0] != 0);
                ++batches;
            }
            if (batches < 3) { ::close(fd); return; }

            // CLOSE
            if (!rpc(fd, 0x04, {}, rop, rp) || rop != 0x83) { ::close(fd); return; }
            ::close(fd);
            passed.fetch_add(1);
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    EXPECT_EQ(passed.load(), 4);

    // Invalid magic frame returns ERROR (0xFF) cleanly.
    int bad_fd = connect_loopback();
    ASSERT_GE(bad_fd, 0);
    const std::array<uint8_t, 7> bad_hdr = {0x00, 0x01, 0x01, 0, 0, 0, 0};
    ASSERT_TRUE(write_all(bad_fd, bad_hdr.data(), bad_hdr.size()));
    std::array<uint8_t, 7> err_hdr{};
    ASSERT_TRUE(read_all(bad_fd, err_hdr.data(), err_hdr.size()));
    EXPECT_EQ(err_hdr[2], 0xFF);
    ::close(bad_fd);

    srv.stop();
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}
#endif

TEST(SqlIntegration, Phase7VacuumFullShrinksEncryptedAndPlaintextFileSize)
{
    for (const std::string& enc_key : {std::string{""}, std::string{"vacuum-full-secret-key"}}) {
        const auto path =
            temp_db_path(enc_key.empty() ? "phase7_vacfull_plain" : "phase7_vacfull_enc");
        Config cfg{};
        cfg.sync_on_commit = false;
        cfg.encryption_key = enc_key;
        auto db_res = Database::open(path, cfg);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto& db = **db_res;
        auto admin_sess = db.create_session();

        // Create a user so __tdb_users must survive VACUUM FULL.
        ASSERT_TRUE(
            db.upsert_user(*admin_sess, "alice", "s3cr3t", UserRole::Viewer, {}).has_value());
        ASSERT_TRUE(
            db.execute("CREATE TABLE items (id INT PRIMARY KEY, body VARCHAR(512));").has_value());

        const std::string payload(200, 'z');
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        for (int i = 1; i <= 2000; ++i) {
            ASSERT_TRUE(db.execute("INSERT INTO items VALUES (" + std::to_string(i) + ", '" +
                                   payload + "');")
                            .has_value());
        }
        ASSERT_TRUE(db.execute("COMMIT;").has_value());
        ASSERT_TRUE(db.checkpoint().has_value());

        const auto size_before = std::filesystem::file_size(path);

        // Delete 1,900 rows and verify VACUUM FULL rejects inside active txn.
        ASSERT_TRUE(db.execute("DELETE FROM items WHERE id > 100;").has_value());
        ASSERT_TRUE(db.execute("BEGIN;").has_value());
        auto inside_txn = db.execute("VACUUM FULL;");
        ASSERT_FALSE(inside_txn.has_value());
        EXPECT_EQ(inside_txn.error().code, ErrorCode::TxAborted);
        ASSERT_TRUE(db.execute("ROLLBACK;").has_value());

        auto vac = db.execute("VACUUM FULL;");
        ASSERT_TRUE(vac.has_value()) << vac.error().message;

        const auto size_after = std::filesystem::file_size(path);
        EXPECT_LT(size_after, size_before / 2)
            << "before=" << size_before << " after=" << size_after << " enc=" << !enc_key.empty();

        auto count_res = db.execute("SELECT COUNT(*) FROM items;");
        ASSERT_TRUE(count_res.has_value());
        ASSERT_EQ(count_res->rows.size(), 1U);
        EXPECT_EQ(std::get<int64_t>(count_res->rows[0][0]), 100);

        auto users = db.list_users(*admin_sess);
        ASSERT_TRUE(users.has_value());
        EXPECT_FALSE(users->empty());

        admin_sess.reset();
        db_res->reset();
        std::filesystem::remove(path);
        std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
    }
}

TEST(SqlIntegration, Phase8PreparedPlanCacheInvalidatesOnSchemaChange)
{
    const auto path = temp_db_path("phase8_plan_cache_invalidate");
    Config cfg{};
    cfg.sync_on_commit = false;
    auto db_res = Database::open(path, cfg);
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;
    auto sess = db.create_session();

    ASSERT_TRUE(sess->execute("CREATE TABLE t (id INT PRIMARY KEY, v VARCHAR(32));").has_value());
    ASSERT_TRUE(sess->execute("INSERT INTO t VALUES (1, 'alpha'), (2, 'beta');").has_value());

    auto ps = sess->prepare("SELECT id, v FROM t WHERE id = ?;");
    ASSERT_TRUE(ps.has_value());
    const std::array<Value, 1> p1{int64_t{1}};
    auto r1 = sess->execute_prepared(ps->id, p1);
    ASSERT_TRUE(r1.has_value());
    ASSERT_EQ(r1->rows.size(), 1U);
    EXPECT_TRUE(r1->used_index);
    EXPECT_EQ(std::get<std::string>(r1->rows[0][1]), "alpha");

    // Alter schema (bumps catalog_epoch_) and re-execute the same prepared statement.
    ASSERT_TRUE(sess->execute("ALTER TABLE t ADD COLUMN c INT;").has_value());
    auto r2 = sess->execute_prepared(ps->id, p1);
    ASSERT_TRUE(r2.has_value()) << r2.error().message;
    ASSERT_EQ(r2->rows.size(), 1U);
    EXPECT_TRUE(r2->used_index);
    EXPECT_EQ(std::get<std::string>(r2->rows[0][1]), "alpha");

    // Also verify SELECT * sees the new column after schema change!
    auto ps_star = sess->prepare("SELECT * FROM t WHERE id = ?;");
    ASSERT_TRUE(ps_star.has_value());
    auto rs1 = sess->execute_prepared(ps_star->id, p1);
    ASSERT_TRUE(rs1.has_value());
    EXPECT_EQ(rs1->columns.size(), 3U);
    ASSERT_TRUE(sess->execute("ALTER TABLE t ADD COLUMN d INT;").has_value());
    auto rs2 = sess->execute_prepared(ps_star->id, p1);
    ASSERT_TRUE(rs2.has_value());
    EXPECT_EQ(rs2->columns.size(), 4U);

    sess.reset();
    db_res->reset();
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase8VectorizedScanFilterAndAggregateMatchesVolcano)
{
    const auto path = temp_db_path("phase8_vectorized");
    Config cfg{};
    cfg.sync_on_commit = false;
    auto db_res = Database::open(path, cfg);
    ASSERT_TRUE(db_res.has_value());
    auto& db = **db_res;

    ASSERT_TRUE(db.execute(
                      "CREATE TABLE sales (id INT, grp INT, tag VARCHAR(16), amt DOUBLE, qty INT);")
                    .has_value());
    ASSERT_TRUE(db.execute("BEGIN;").has_value());
    for (int i = 1; i <= 2500; ++i) {
        const std::string grp = (i % 10 == 0) ? "NULL" : std::to_string(i % 5);
        const std::string tag = (i % 7 == 0) ? "NULL" : ("'t" + std::to_string(i % 4) + "'");
        const std::string amt = (i % 11 == 0) ? "NULL" : std::to_string((i % 20) * 1.5 - 5.0);
        const std::string qty = (i % 13 == 0) ? "NULL" : std::to_string((i % 17) - 8);
        ASSERT_TRUE(db.execute("INSERT INTO sales VALUES (" + std::to_string(i) + ", " + grp +
                               ", " + tag + ", " + amt + ", " + qty + ");")
                        .has_value());
    }
    ASSERT_TRUE(db.execute("COMMIT;").has_value());

    // 1. Ungrouped aggregates (vectorized) vs ORDER BY / HAVING (forces Volcano fallback).
    auto vec_agg = db.execute(
        "SELECT COUNT(*), COUNT(qty), SUM(qty), AVG(qty), MIN(qty), MAX(qty), SUM(amt), AVG(amt) "
        "FROM sales WHERE qty > -5 AND amt >= 0.0;");
    auto vol_agg = db.execute(
        "SELECT COUNT(*), COUNT(qty), SUM(qty), AVG(qty), MIN(qty), MAX(qty), SUM(amt), AVG(amt) "
        "FROM sales WHERE qty > -5 AND amt >= 0.0 HAVING COUNT(*) >= 0;");
    ASSERT_TRUE(vec_agg.has_value()) << vec_agg.error().message;
    ASSERT_TRUE(vol_agg.has_value()) << vol_agg.error().message;
    ASSERT_EQ(vec_agg->rows.size(), 1U);
    ASSERT_EQ(vol_agg->rows.size(), 1U);
    for (std::size_t c = 0; c < vec_agg->rows[0].size(); ++c) {
        if (std::holds_alternative<double>(vec_agg->rows[0][c])) {
            EXPECT_NEAR(std::get<double>(vec_agg->rows[0][c]),
                        std::get<double>(vol_agg->rows[0][c]), 1e-9);
        } else {
            EXPECT_EQ(vec_agg->rows[0][c], vol_agg->rows[0][c]) << "col=" << c;
        }
    }

    // 2. Integer GROUP BY (vectorized vs Volcano via DISTINCT/HAVING).
    auto vec_gb = db.execute(
        "SELECT grp, COUNT(*), SUM(qty), AVG(amt), MIN(tag), MAX(tag) "
        "FROM sales WHERE qty IS NOT NULL GROUP BY grp;");
    auto vol_gb = db.execute(
        "SELECT grp, COUNT(*), SUM(qty), AVG(amt), MIN(tag), MAX(tag) "
        "FROM sales WHERE qty IS NOT NULL GROUP BY grp ORDER BY grp;");
    ASSERT_TRUE(vec_gb.has_value()) << vec_gb.error().message;
    ASSERT_TRUE(vol_gb.has_value()) << vol_gb.error().message;
    EXPECT_EQ(vec_gb->rows.size(), vol_gb->rows.size());

    auto key_of = [](const Value& v) {
        return is_null(v) ? int64_t{-999999} : std::get<int64_t>(v);
    };
    auto vec_rows = vec_gb->rows;
    auto vol_rows = vol_gb->rows;
    std::sort(vec_rows.begin(), vec_rows.end(),
              [&](const Tuple& a, const Tuple& b) { return key_of(a[0]) < key_of(b[0]); });
    std::sort(vol_rows.begin(), vol_rows.end(),
              [&](const Tuple& a, const Tuple& b) { return key_of(a[0]) < key_of(b[0]); });
    for (std::size_t r = 0; r < vec_rows.size(); ++r) {
        EXPECT_EQ(vec_rows[r][0], vol_rows[r][0]);
        EXPECT_EQ(vec_rows[r][1], vol_rows[r][1]);
        EXPECT_EQ(vec_rows[r][2], vol_rows[r][2]);
        EXPECT_NEAR(std::get<double>(vec_rows[r][3]), std::get<double>(vol_rows[r][3]), 1e-9);
        EXPECT_EQ(vec_rows[r][4], vol_rows[r][4]);
        EXPECT_EQ(vec_rows[r][5], vol_rows[r][5]);
    }

    // 3. String GROUP BY.
    auto vec_sgb = db.execute("SELECT tag, COUNT(*), SUM(qty) FROM sales GROUP BY tag;");
    ASSERT_TRUE(vec_sgb.has_value()) << vec_sgb.error().message;
    EXPECT_EQ(vec_sgb->rows.size(), 5U); // NULL, t0, t1, t2, t3

    // 4. INT64 overflow check in SUM().
    ASSERT_TRUE(db.execute("CREATE TABLE ov (x INT);").has_value());
    ASSERT_TRUE(db.execute("INSERT INTO ov VALUES (9223372036854775800), (100);").has_value());
    auto ov = db.execute("SELECT SUM(x) FROM ov;");
    ASSERT_FALSE(ov.has_value());
    EXPECT_EQ(ov.error().code, ErrorCode::InvalidArgument);

    db_res->reset();
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase9SetOperationsAndViewsPersistence)
{
    const auto path = temp_db_path("phase9_setops_views");
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        Database& db = **db_res;

        ASSERT_TRUE(db.execute("CREATE TABLE a (id INT, val VARCHAR);").has_value());
        ASSERT_TRUE(db.execute("CREATE TABLE b (id INT, val VARCHAR);").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO a VALUES (1, 'x'), (2, 'y'), (2, 'y'), (3, 'z');").has_value());
        ASSERT_TRUE(db.execute("INSERT INTO b VALUES (2, 'y'), (3, 'z'), (4, 'w');").has_value());

        // UNION (dedup, column names from left)
        auto u = db.execute("SELECT id AS k, val FROM a UNION SELECT id, val FROM b ORDER BY k;");
        ASSERT_TRUE(u.has_value()) << u.error().message;
        ASSERT_EQ(u->columns.size(), 2U);
        EXPECT_EQ(u->columns[0], "k");
        ASSERT_EQ(u->rows.size(), 4U);
        EXPECT_EQ(std::get<int64_t>(u->rows[0][0]), 1);
        EXPECT_EQ(std::get<int64_t>(u->rows[3][0]), 4);

        // UNION ALL (keeps duplicates + LIMIT/OFFSET)
        auto ua = db.execute("SELECT id FROM a UNION ALL SELECT id FROM b ORDER BY id LIMIT 4 OFFSET 1;");
        ASSERT_TRUE(ua.has_value()) << ua.error().message;
        ASSERT_EQ(ua->rows.size(), 4U);
        EXPECT_EQ(std::get<int64_t>(ua->rows[0][0]), 2);
        EXPECT_EQ(std::get<int64_t>(ua->rows[1][0]), 2);
        EXPECT_EQ(std::get<int64_t>(ua->rows[2][0]), 2);
        EXPECT_EQ(std::get<int64_t>(ua->rows[3][0]), 3);

        // INTERSECT & INTERSECT ALL
        auto inter = db.execute("SELECT id FROM a INTERSECT SELECT id FROM b ORDER BY id;");
        ASSERT_TRUE(inter.has_value()) << inter.error().message;
        ASSERT_EQ(inter->rows.size(), 2U);
        EXPECT_EQ(std::get<int64_t>(inter->rows[0][0]), 2);
        EXPECT_EQ(std::get<int64_t>(inter->rows[1][0]), 3);

        // EXCEPT & EXCEPT ALL
        auto exc = db.execute("SELECT id FROM a EXCEPT SELECT id FROM b ORDER BY id;");
        ASSERT_TRUE(exc.has_value()) << exc.error().message;
        ASSERT_EQ(exc->rows.size(), 1U);
        EXPECT_EQ(std::get<int64_t>(exc->rows[0][0]), 1);

        auto exc_all = db.execute("SELECT id FROM a EXCEPT ALL SELECT id FROM b ORDER BY id;");
        ASSERT_TRUE(exc_all.has_value()) << exc_all.error().message;
        ASSERT_EQ(exc_all->rows.size(), 2U);
        EXPECT_EQ(std::get<int64_t>(exc_all->rows[0][0]), 1);
        EXPECT_EQ(std::get<int64_t>(exc_all->rows[1][0]), 2);

        // Column count mismatch rejected
        auto bad_setop = db.execute("SELECT id, val FROM a UNION SELECT id FROM b;");
        ASSERT_FALSE(bad_setop.has_value());
        EXPECT_EQ(bad_setop.error().code, ErrorCode::SemanticError);

        // CREATE VIEW + CREATE OR REPLACE VIEW + nested view
        ASSERT_TRUE(db.execute("CREATE VIEW v_a AS SELECT id, val FROM a WHERE id >= 2;").has_value());
        ASSERT_TRUE(db.execute("CREATE OR REPLACE VIEW v_a AS SELECT DISTINCT id, val FROM a WHERE id >= 2;").has_value());
        ASSERT_TRUE(db.execute("CREATE VIEW v_combo AS SELECT id, val FROM v_a UNION SELECT id, val FROM b;").has_value());
        auto vc = db.execute("SELECT id FROM v_combo ORDER BY id;");
        ASSERT_TRUE(vc.has_value()) << vc.error().message;
        ASSERT_EQ(vc->rows.size(), 3U);
        EXPECT_EQ(std::get<int64_t>(vc->rows[0][0]), 2);
        EXPECT_EQ(std::get<int64_t>(vc->rows[1][0]), 3);
        EXPECT_EQ(std::get<int64_t>(vc->rows[2][0]), 4);

        // Self-join on view works (not falsely rejected as cycle)
        auto sj = db.execute("SELECT x.id FROM v_a x JOIN v_a y ON x.id = y.id ORDER BY x.id;");
        ASSERT_TRUE(sj.has_value()) << sj.error().message;
        EXPECT_EQ(sj->rows.size(), 2U);

        // View cycle detection (v_cyc1 -> v_cyc2 -> v_cyc1)
        ASSERT_TRUE(db.execute("CREATE VIEW v_cyc1 AS SELECT * FROM v_cyc2;").has_value());
        ASSERT_TRUE(db.execute("CREATE VIEW v_cyc2 AS SELECT * FROM v_cyc1;").has_value());
        auto cyc = db.execute("SELECT * FROM v_cyc1;");
        ASSERT_FALSE(cyc.has_value());
        EXPECT_EQ(cyc.error().code, ErrorCode::SemanticError);
        ASSERT_TRUE(db.execute("DROP VIEW v_cyc2;").has_value());
        ASSERT_TRUE(db.execute("DROP VIEW v_cyc1;").has_value());

        // VACUUM FULL preserves views
        ASSERT_TRUE(db.execute("VACUUM FULL;").has_value());
        auto vc_after_vac = db.execute("SELECT id FROM v_combo ORDER BY id;");
        ASSERT_TRUE(vc_after_vac.has_value()) << vc_after_vac.error().message;
        EXPECT_EQ(vc_after_vac->rows.size(), 3U);
    }

    // Reopen persistence check (TDB4 tail)
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        Database& db = **db_res;
        auto vres = db.execute("SELECT id FROM v_combo ORDER BY id;");
        ASSERT_TRUE(vres.has_value()) << vres.error().message;
        ASSERT_EQ(vres->rows.size(), 3U);
        EXPECT_EQ(std::get<int64_t>(vres->rows[0][0]), 2);
        EXPECT_EQ(std::get<int64_t>(vres->rows[2][0]), 4);
        ASSERT_TRUE(db.execute("DROP VIEW v_combo;").has_value());
        ASSERT_TRUE(db.execute("DROP VIEW IF EXISTS v_combo;").has_value());
        EXPECT_FALSE(db.execute("DROP VIEW v_combo;").has_value());
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase9WindowFunctionsPartitionRankLagRunningAgg)
{
    const auto path = temp_db_path("phase9_window_funcs");
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        Database& db = **db_res;

        ASSERT_TRUE(db.execute("CREATE TABLE scores (id INT, dept VARCHAR, val INT);").has_value());
        ASSERT_TRUE(db.execute(
            "INSERT INTO scores VALUES "
            "(1, 'eng', 100), (2, 'eng', 100), (3, 'eng', 80), "
            "(4, 'sales', 50), (5, 'sales', NULL), (6, 'sales', 70);").has_value());

        // ROW_NUMBER, RANK, DENSE_RANK with ties and partitions
        auto rk = db.execute(
            "SELECT id, "
            "ROW_NUMBER() OVER (PARTITION BY dept ORDER BY val DESC, id ASC) AS rn, "
            "RANK() OVER (PARTITION BY dept ORDER BY val DESC) AS r, "
            "DENSE_RANK() OVER (PARTITION BY dept ORDER BY val DESC) AS dr "
            "FROM scores WHERE dept = 'eng' ORDER BY id;");
        ASSERT_TRUE(rk.has_value()) << rk.error().message;
        ASSERT_EQ(rk->rows.size(), 3U);
        EXPECT_EQ(std::get<int64_t>(rk->rows[0][1]), 1);
        EXPECT_EQ(std::get<int64_t>(rk->rows[0][2]), 1);
        EXPECT_EQ(std::get<int64_t>(rk->rows[0][3]), 1);
        EXPECT_EQ(std::get<int64_t>(rk->rows[1][1]), 2);
        EXPECT_EQ(std::get<int64_t>(rk->rows[1][2]), 1); // tie
        EXPECT_EQ(std::get<int64_t>(rk->rows[1][3]), 1); // tie
        EXPECT_EQ(std::get<int64_t>(rk->rows[2][1]), 3);
        EXPECT_EQ(std::get<int64_t>(rk->rows[2][2]), 3); // gap
        EXPECT_EQ(std::get<int64_t>(rk->rows[2][3]), 2); // no gap

        // LAG, LEAD with custom offset & default, FIRST_VALUE, LAST_VALUE
        auto ll = db.execute(
            "SELECT id, "
            "LAG(val, 1, -1) OVER (PARTITION BY dept ORDER BY id) AS prev_v, "
            "LEAD(val, 2, -2) OVER (PARTITION BY dept ORDER BY id) AS next2_v, "
            "FIRST_VALUE(val) OVER (PARTITION BY dept ORDER BY id) AS fv, "
            "LAST_VALUE(val) OVER (PARTITION BY dept ORDER BY id) AS lv "
            "FROM scores WHERE dept = 'eng' ORDER BY id;");
        ASSERT_TRUE(ll.has_value()) << ll.error().message;
        ASSERT_EQ(ll->rows.size(), 3U);
        EXPECT_EQ(std::get<int64_t>(ll->rows[0][1]), -1);
        EXPECT_EQ(std::get<int64_t>(ll->rows[0][2]), 80);
        EXPECT_EQ(std::get<int64_t>(ll->rows[0][3]), 100);
        EXPECT_EQ(std::get<int64_t>(ll->rows[0][4]), 100);
        EXPECT_EQ(std::get<int64_t>(ll->rows[1][1]), 100);
        EXPECT_EQ(std::get<int64_t>(ll->rows[1][2]), -2);
        EXPECT_EQ(std::get<int64_t>(ll->rows[2][4]), 80);

        // Running SUM/AVG/COUNT with peer grouping + empty OVER ()
        auto run = db.execute(
            "SELECT id, "
            "SUM(val) OVER (PARTITION BY dept ORDER BY val DESC) AS run_sum, "
            "COUNT(val) OVER (PARTITION BY dept ORDER BY val DESC) AS run_cnt, "
            "AVG(val) OVER () AS total_avg, "
            "COUNT(*) OVER () AS total_rows "
            "FROM scores WHERE dept = 'eng' ORDER BY id;");
        ASSERT_TRUE(run.has_value()) << run.error().message;
        ASSERT_EQ(run->rows.size(), 3U);
        EXPECT_EQ(std::get<int64_t>(run->rows[0][1]), 200); // peer group (100, 100)
        EXPECT_EQ(std::get<int64_t>(run->rows[1][1]), 200);
        EXPECT_EQ(std::get<int64_t>(run->rows[2][1]), 280);
        EXPECT_EQ(std::get<int64_t>(run->rows[2][2]), 3);
        EXPECT_NEAR(std::get<double>(run->rows[0][3]), 280.0 / 3.0, 1e-6);
        EXPECT_EQ(std::get<int64_t>(run->rows[0][4]), 3);

        // NULL handling in sales partition (NULLS FIRST in ORDER BY val ASC)
        auto snull = db.execute(
            "SELECT id, COUNT(val) OVER (PARTITION BY dept) AS non_null_cnt, "
            "SUM(val) OVER (PARTITION BY dept) AS ssum, "
            "MIN(val) OVER (PARTITION BY dept) AS smin, "
            "MAX(val) OVER (PARTITION BY dept) AS smax "
            "FROM scores WHERE dept = 'sales' ORDER BY id;");
        ASSERT_TRUE(snull.has_value()) << snull.error().message;
        ASSERT_EQ(snull->rows.size(), 3U);
        EXPECT_EQ(std::get<int64_t>(snull->rows[0][1]), 2);
        EXPECT_EQ(std::get<int64_t>(snull->rows[0][2]), 120);
        EXPECT_EQ(std::get<int64_t>(snull->rows[0][3]), 50);
        EXPECT_EQ(std::get<int64_t>(snull->rows[0][4]), 70);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase9CorrelatedSubqueriesAndAutoIncrement)
{
    const auto path = temp_db_path("phase9_correlated_autoinc");
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        Database& db = **db_res;

        // SERIAL & AUTO_INCREMENT schemas
        ASSERT_TRUE(db.execute("CREATE TABLE users (id SERIAL PRIMARY KEY, name VARCHAR);").has_value());
        ASSERT_TRUE(db.execute("CREATE TABLE orders (id INT PRIMARY KEY AUTO_INCREMENT, user_id INT, amount INT);").has_value());

        // Omitted AUTO_INCREMENT + RETURNING
        auto r1 = db.execute("INSERT INTO users (name) VALUES ('Alice') RETURNING id, name;");
        ASSERT_TRUE(r1.has_value()) << r1.error().message;
        ASSERT_EQ(r1->rows.size(), 1U);
        EXPECT_EQ(std::get<int64_t>(r1->rows[0][0]), 1);

        auto r2 = db.execute("INSERT INTO users VALUES (NULL, 'Bob'), (10, 'Carol'), (NULL, 'Dave') RETURNING id;");
        ASSERT_TRUE(r2.has_value()) << r2.error().message;
        ASSERT_EQ(r2->rows.size(), 3U);
        EXPECT_EQ(std::get<int64_t>(r2->rows[0][0]), 2);
        EXPECT_EQ(std::get<int64_t>(r2->rows[1][0]), 10);
        EXPECT_EQ(std::get<int64_t>(r2->rows[2][0]), 11);

        ASSERT_TRUE(db.execute("INSERT INTO orders (user_id, amount) VALUES (1, 100), (1, 250), (2, 50), (10, 500);").has_value());

        // Correlated EXISTS
        auto ex = db.execute(
            "SELECT u.name FROM users u "
            "WHERE EXISTS (SELECT 1 FROM orders o WHERE o.user_id = u.id AND o.amount >= 200) "
            "ORDER BY u.id;");
        ASSERT_TRUE(ex.has_value()) << ex.error().message;
        ASSERT_EQ(ex->rows.size(), 2U);
        EXPECT_EQ(std::get<std::string>(ex->rows[0][0]), "Alice");
        EXPECT_EQ(std::get<std::string>(ex->rows[1][0]), "Carol");

        // Correlated NOT EXISTS
        auto nex = db.execute(
            "SELECT u.name FROM users u "
            "WHERE NOT EXISTS (SELECT 1 FROM orders o WHERE o.user_id = u.id) "
            "ORDER BY u.id;");
        ASSERT_TRUE(nex.has_value()) << nex.error().message;
        ASSERT_EQ(nex->rows.size(), 1U);
        EXPECT_EQ(std::get<std::string>(nex->rows[0][0]), "Dave");

        // Correlated scalar subquery in SELECT list
        auto sc = db.execute(
            "SELECT u.name, (SELECT MAX(o.amount) FROM orders o WHERE o.user_id = u.id) AS max_amt "
            "FROM users u ORDER BY u.id;");
        ASSERT_TRUE(sc.has_value()) << sc.error().message;
        ASSERT_EQ(sc->rows.size(), 4U);
        EXPECT_EQ(std::get<int64_t>(sc->rows[0][1]), 250);
        EXPECT_EQ(std::get<int64_t>(sc->rows[1][1]), 50);
        EXPECT_EQ(std::get<int64_t>(sc->rows[2][1]), 500);
        EXPECT_TRUE(std::holds_alternative<std::monostate>(sc->rows[3][1]));

        // Correlated IN subquery + nested correlation
        auto nest = db.execute(
            "SELECT u.name FROM users u "
            "WHERE EXISTS ("
            "  SELECT 1 FROM orders o WHERE o.user_id = u.id "
            "  AND o.amount = (SELECT MAX(o2.amount) FROM orders o2 WHERE o2.user_id = u.id) "
            "  AND o.amount >= 100"
            ") ORDER BY u.id;");
        ASSERT_TRUE(nest.has_value()) << nest.error().message;
        ASSERT_EQ(nest->rows.size(), 2U);
        EXPECT_EQ(std::get<std::string>(nest->rows[0][0]), "Alice");
        EXPECT_EQ(std::get<std::string>(nest->rows[1][0]), "Carol");

        // VACUUM FULL preserves auto_increment counter
        ASSERT_TRUE(db.execute("VACUUM FULL;").has_value());
        auto r3 = db.execute("INSERT INTO users (name) VALUES ('Eve') RETURNING id;");
        ASSERT_TRUE(r3.has_value()) << r3.error().message;
        EXPECT_EQ(std::get<int64_t>(r3->rows[0][0]), 12);
    }

    // Reopen preserves auto_increment counter (TDB4 TLV tag 2)
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        Database& db = **db_res;
        auto r4 = db.execute("INSERT INTO users (name) VALUES ('Frank') RETURNING id;");
        ASSERT_TRUE(r4.has_value()) << r4.error().message;
        EXPECT_EQ(std::get<int64_t>(r4->rows[0][0]), 13);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase9NumericDecimalExactArithmeticAndUuidRoundTrip)
{
    const auto path = temp_db_path("phase9_numeric_uuid");
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        Database& db = **db_res;

        ASSERT_TRUE(db.execute(
            "CREATE TABLE ledger (id UUID PRIMARY KEY, amount NUMERIC(18, 2));").has_value());
        ASSERT_TRUE(db.execute(
            "INSERT INTO ledger VALUES "
            "('550e8400-e29b-41d4-a716-446655440001', '0.10'), "
            "('550e8400-e29b-41d4-a716-446655440002', '0.20'), "
            "('550e8400-e29b-41d4-a716-446655440003', '100.55');").has_value());

        // Exact decimal arithmetic: 0.10 + 0.20 == 0.30 (zero binary float drift!)
        auto sum_res = db.execute(
            "SELECT SUM(amount), AVG(amount), MIN(amount), MAX(amount) FROM ledger;");
        ASSERT_TRUE(sum_res.has_value()) << sum_res.error().message;
        EXPECT_EQ(value_to_string(sum_res->rows[0][0]), "100.85");
        EXPECT_EQ(value_to_string(sum_res->rows[0][2]), "0.10");
        EXPECT_EQ(value_to_string(sum_res->rows[0][3]), "100.55");

        auto exact = db.execute(
            "SELECT CAST('0.10' AS NUMERIC(10, 2)) + CAST('0.20' AS NUMERIC(10, 2)), "
            "CAST('12.345' AS NUMERIC(10, 2)), "
            "CAST('10.00' AS NUMERIC(10, 2)) * CAST('1.08' AS NUMERIC(10, 2)), "
            "CAST('10.00' AS NUMERIC(10, 2)) / CAST('4' AS NUMERIC(10, 0));");
        ASSERT_TRUE(exact.has_value()) << exact.error().message;
        EXPECT_EQ(value_to_string(exact->rows[0][0]), "0.30");
        EXPECT_EQ(value_to_string(exact->rows[0][1]), "12.35");
        EXPECT_EQ(value_to_string(exact->rows[0][2]), "10.8000");

        // Indexed UUID point lookup
        auto lk = db.execute(
            "SELECT amount FROM ledger WHERE id = '550e8400-e29b-41d4-a716-446655440002';");
        ASSERT_TRUE(lk.has_value()) << lk.error().message;
        EXPECT_TRUE(lk->used_index);
        ASSERT_EQ(lk->rows.size(), 1U);
        EXPECT_EQ(value_to_string(lk->rows[0][0]), "0.20");

        // GEN_RANDOM_UUID() generates valid distinct v4 UUIDs
        auto gen = db.execute("SELECT GEN_RANDOM_UUID(), GEN_RANDOM_UUID();");
        ASSERT_TRUE(gen.has_value()) << gen.error().message;
        const std::string u1 = value_to_string(gen->rows[0][0]);
        const std::string u2 = value_to_string(gen->rows[0][1]);
        EXPECT_EQ(u1.size(), 36U);
        EXPECT_EQ(u1[14], '4');
        EXPECT_NE(u1, u2);
    }

    // Reopen persistence check
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        auto q = (*db_res)->execute(
            "SELECT id, amount FROM ledger WHERE id = '550e8400-e29b-41d4-a716-446655440001';");
        ASSERT_TRUE(q.has_value()) << q.error().message;
        ASSERT_EQ(q->rows.size(), 1U);
        EXPECT_EQ(value_to_string(q->rows[0][0]), "550e8400-e29b-41d4-a716-446655440001");
        EXPECT_EQ(value_to_string(q->rows[0][1]), "0.10");
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase9TriggersBeforeAfterInsertUpdateDeleteAndRollback)
{
    const auto path = temp_db_path("phase9_triggers");
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        Database& db = **db_res;

        ASSERT_TRUE(db.execute("CREATE TABLE items (id INT PRIMARY KEY, qty INT CHECK (qty >= 0));").has_value());
        ASSERT_TRUE(db.execute("CREATE TABLE audit_log (kind VARCHAR, item_id INT, old_qty INT, new_qty INT);").has_value());
        ASSERT_TRUE(db.execute("CREATE TABLE guard (v INT CHECK (v > 0));").has_value());

        auto t_ins = db.execute(
            "CREATE TRIGGER trg_ins AFTER INSERT ON items FOR EACH ROW "
            "BEGIN INSERT INTO audit_log VALUES ('INS', NEW.id, NULL, NEW.qty); END;");
        ASSERT_TRUE(t_ins.has_value()) << t_ins.error().message;
        auto t_upd = db.execute(
            "CREATE TRIGGER trg_upd AFTER UPDATE ON items FOR EACH ROW "
            "BEGIN INSERT INTO audit_log VALUES ('UPD', NEW.id, OLD.qty, NEW.qty); END;");
        ASSERT_TRUE(t_upd.has_value()) << t_upd.error().message;
        auto t_del = db.execute(
            "CREATE TRIGGER trg_del AFTER DELETE ON items FOR EACH ROW "
            "BEGIN INSERT INTO audit_log VALUES ('DEL', OLD.id, OLD.qty, NULL); END;");
        ASSERT_TRUE(t_del.has_value()) << t_del.error().message;

        // Trigger failure rolls back the triggering INSERT!
        auto t_grd = db.execute(
            "CREATE TRIGGER trg_guard BEFORE INSERT ON items FOR EACH ROW "
            "BEGIN INSERT INTO guard VALUES (NEW.qty); END;");
        ASSERT_TRUE(t_grd.has_value()) << t_grd.error().message;

        ASSERT_TRUE(db.execute("INSERT INTO items VALUES (1, 10);").has_value());
        auto bad_ins = db.execute("INSERT INTO items VALUES (2, 0);"); // fails guard CHECK (v > 0)
        ASSERT_FALSE(bad_ins.has_value());
        auto items_after_fail = db.execute("SELECT id FROM items ORDER BY id;");
        ASSERT_TRUE(items_after_fail.has_value());
        ASSERT_EQ(items_after_fail->rows.size(), 1U); // row 2 was rolled back!

        ASSERT_TRUE(db.execute("UPDATE items SET qty = 25 WHERE id = 1;").has_value());
        ASSERT_TRUE(db.execute("DELETE FROM items WHERE id = 1;").has_value());

        auto log = db.execute("SELECT kind, item_id, old_qty, new_qty FROM audit_log;");
        ASSERT_TRUE(log.has_value()) << log.error().message;
        ASSERT_EQ(log->rows.size(), 3U);
        EXPECT_EQ(std::get<std::string>(log->rows[0][0]), "INS");
        EXPECT_EQ(std::get<int64_t>(log->rows[0][3]), 10);
        EXPECT_EQ(std::get<std::string>(log->rows[1][0]), "UPD");
        EXPECT_EQ(std::get<int64_t>(log->rows[1][2]), 10);
        EXPECT_EQ(std::get<int64_t>(log->rows[1][3]), 25);
        EXPECT_EQ(std::get<std::string>(log->rows[2][0]), "DEL");
        EXPECT_EQ(std::get<int64_t>(log->rows[2][2]), 25);

        // VACUUM FULL preserves triggers
        ASSERT_TRUE(db.execute("VACUUM FULL;").has_value());
        ASSERT_TRUE(db.execute("DROP TRIGGER trg_guard;").has_value());
        ASSERT_TRUE(db.execute("DROP TRIGGER IF EXISTS trg_guard;").has_value());
    }

    // Reopen persistence check (TDB4 TLV tag 3)
    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        ASSERT_TRUE((*db_res)->execute("INSERT INTO items VALUES (5, 7);").has_value());
        auto log = (*db_res)->execute("SELECT kind, item_id FROM audit_log WHERE item_id = 5;");
        ASSERT_TRUE(log.has_value()) << log.error().message;
        ASSERT_EQ(log->rows.size(), 1U);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase9FullTextSearchIndexAndBm25Ranking)
{
    const auto path = temp_db_path("phase9_fts_bm25");
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        Database& db = **db_res;

        ASSERT_TRUE(db.execute("CREATE TABLE docs (id INT PRIMARY KEY, body VARCHAR);").has_value());
        ASSERT_TRUE(db.execute(
            "INSERT INTO docs VALUES "
            "(1, 'ACID transactions with MVCC snapshots and WAL recovery'), "
            "(2, 'MVCC MVCC MVCC concurrency control and ACID ACID isolation'), "
            "(3, 'BPlusTree page compression and buffer pool eviction');").has_value());
        ASSERT_TRUE(db.execute("CREATE FULLTEXT INDEX idx_docs_body ON docs (body);").has_value());

        auto q = db.execute(
            "SELECT id, MATCH(body, 'acid mvcc') AS score FROM docs "
            "WHERE MATCH(body, 'acid mvcc') > 0 "
            "ORDER BY MATCH(body, 'acid mvcc') DESC;");
        ASSERT_TRUE(q.has_value()) << q.error().message;
        ASSERT_EQ(q->rows.size(), 2U);
        EXPECT_EQ(std::get<int64_t>(q->rows[0][0]), 2); // higher term freq scores higher
        EXPECT_EQ(std::get<int64_t>(q->rows[1][0]), 1);
        EXPECT_GT(std::get<double>(q->rows[0][1]), std::get<double>(q->rows[1][1]));

        // Update + delete maintain FTS index cleanly
        ASSERT_TRUE(db.execute("INSERT INTO docs VALUES (4, 'ACID durability test');").has_value());
        ASSERT_TRUE(db.execute("UPDATE docs SET body = 'unrelated text' WHERE id = 1;").has_value());
        ASSERT_TRUE(db.execute("DELETE FROM docs WHERE id = 2;").has_value());

        auto q2 = db.execute("SELECT id FROM docs WHERE MATCH(body, 'acid') > 0;");
        ASSERT_TRUE(q2.has_value()) << q2.error().message;
        ASSERT_EQ(q2->rows.size(), 1U);
        EXPECT_EQ(std::get<int64_t>(q2->rows[0][0]), 4);

        ASSERT_TRUE(db.execute("VACUUM FULL;").has_value());
        ASSERT_TRUE(db.execute("DROP INDEX idx_docs_body;").has_value());
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase10FtsStemmingPhrasePrefixNegationAndRealBm25)
{
    const auto path = temp_db_path("phase10_fts_lite");
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));

    {
        auto db_res = Database::open(path);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
        Database& db = **db_res;

        ASSERT_TRUE(db.execute("CREATE TABLE corpus (id INT PRIMARY KEY, body VARCHAR);").has_value());
        for (int i = 1; i <= 20; ++i) {
            const std::string body =
                (i == 1)
                    ? "database engine supports ACID transactions and rareword"
                : (i == 2)
                    ? "transactions are ACID in this database"
                : (i == 3)
                    ? "nosql database for documents"
                    : "general database storage notes row " + std::to_string(i);
            ASSERT_TRUE(db.execute("INSERT INTO corpus VALUES (" + std::to_string(i) + ", '" +
                                   body + "');")
                            .has_value());
        }
        ASSERT_TRUE(db.execute("CREATE FULLTEXT INDEX idx_corpus_body ON corpus (body);").has_value());

        // Real BM25 IDF: rareword (df=1/20) scores strictly higher than database (df=20/20)
        auto s_rare = db.execute("SELECT MATCH(body, 'rareword') FROM corpus WHERE id = 1;");
        auto s_common = db.execute("SELECT MATCH(body, 'database') FROM corpus WHERE id = 1;");
        ASSERT_TRUE(s_rare.has_value() && s_common.has_value());
        ASSERT_EQ(s_rare->rows.size(), 1u);
        ASSERT_EQ(s_common->rows.size(), 1u);
        EXPECT_GT(std::get<double>(s_rare->rows[0][0]), std::get<double>(s_common->rows[0][0]));

        // Exact phrase matches id=1 only, not id=2
        auto phr = db.execute(
            "SELECT id FROM corpus WHERE MATCH(body, '\"acid transactions\"') > 0;");
        ASSERT_TRUE(phr.has_value()) << phr.error().message;
        ASSERT_EQ(phr->rows.size(), 1u);
        EXPECT_EQ(std::get<int64_t>(phr->rows[0][0]), 1);

        // Negation excludes id=3 (nosql)
        auto neg = db.execute(
            "SELECT id FROM corpus WHERE MATCH(body, 'database -nosql') > 0;");
        ASSERT_TRUE(neg.has_value()) << neg.error().message;
        EXPECT_EQ(neg->rows.size(), 19u);

        // Stemming: 'running' query matches 'runs' — test via inline literal
        auto stem_q = db.execute("SELECT MATCH('she runs fast', 'running') FROM corpus WHERE id = 1;");
        ASSERT_TRUE(stem_q.has_value());
        EXPECT_GT(std::get<double>(stem_q->rows[0][0]), 0.0);

        // Prefix: 'datab*' matches all 20 rows
        auto pref = db.execute("SELECT id FROM corpus WHERE MATCH(body, 'datab*') > 0;");
        ASSERT_TRUE(pref.has_value());
        EXPECT_EQ(pref->rows.size(), 20u);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase10NativeWireServerEnforcesAuthAndDbUserRbac)
{
    const auto path = temp_db_path("phase10_wire_auth");
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));

    auto db_res = Database::open(path);
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto shared_db = std::shared_ptr<Database>(std::move(*db_res));
    ASSERT_TRUE(shared_db->execute("CREATE TABLE public_tbl (id INT PRIMARY KEY, v VARCHAR);")
                    .has_value());
    ASSERT_TRUE(shared_db->execute("INSERT INTO public_tbl VALUES (1, 'hello');").has_value());
    ASSERT_TRUE(shared_db->execute("CREATE TABLE secret_tbl (id INT PRIMARY KEY, s VARCHAR);")
                    .has_value());
    ASSERT_TRUE(shared_db->execute("INSERT INTO secret_tbl VALUES (1, 'top_secret');").has_value());

    auto admin_sess = shared_db->create_session();
    ASSERT_TRUE(shared_db->upsert_user(*admin_sess, "reader", "pw123", UserRole::Viewer,
                                       {"public_tbl"})
                    .has_value());

    server::WireServerConfig cfg{};
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.require_auth = true;
    server::WireServer srv(shared_db, cfg);
    ASSERT_TRUE(srv.start().has_value());
    const uint16_t port = srv.bound_port();

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(fd, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    ASSERT_EQ(::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);

    auto put_u32_be = [](std::vector<uint8_t>& b, uint32_t v) {
        b.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
        b.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
        b.push_back(static_cast<uint8_t>(v & 0xffu));
    };
    auto put_str = [&](std::vector<uint8_t>& b, std::string_view s) {
        put_u32_be(b, static_cast<uint32_t>(s.size()));
        b.insert(b.end(), s.begin(), s.end());
    };
    auto read_i32_be = [](const uint8_t* p) -> int32_t {
        return static_cast<int32_t>((static_cast<uint32_t>(p[0]) << 24) |
                                    (static_cast<uint32_t>(p[1]) << 16) |
                                    (static_cast<uint32_t>(p[2]) << 8) |
                                    static_cast<uint32_t>(p[3]));
    };
    auto rpc = [&](uint8_t op, const std::vector<uint8_t>& payload,
                   uint8_t& resp_op, std::vector<uint8_t>& resp_payload) -> bool {
        std::vector<uint8_t> frame = {0x54, 0x01, op};
        put_u32_be(frame, static_cast<uint32_t>(payload.size()));
        frame.insert(frame.end(), payload.begin(), payload.end());
        std::size_t sent = 0;
        while (sent < frame.size()) {
            ssize_t r = ::send(fd, frame.data() + sent, frame.size() - sent, 0);
            if (r <= 0) return false;
            sent += static_cast<std::size_t>(r);
        }
        std::array<uint8_t, 7> hdr{};
        std::size_t got = 0;
        while (got < hdr.size()) {
            ssize_t r = ::recv(fd, hdr.data() + got, hdr.size() - got, 0);
            if (r <= 0) return false;
            got += static_cast<std::size_t>(r);
        }
        resp_op = hdr[2];
        const auto rlen = static_cast<uint32_t>(read_i32_be(hdr.data() + 3));
        resp_payload.resize(rlen);
        got = 0;
        while (got < rlen) {
            ssize_t r = ::recv(fd, resp_payload.data() + got, rlen - got, 0);
            if (r <= 0) return false;
            got += static_cast<std::size_t>(r);
        }
        return true;
    };

    uint8_t rop = 0;
    std::vector<uint8_t> rp;

    // 1. PING allowed before auth
    ASSERT_TRUE(rpc(0x01, {}, rop, rp));
    EXPECT_EQ(rop, 0x81);

    // 2. QUERY rejected before auth with PermissionDenied
    std::vector<uint8_t> q_pub;
    put_str(q_pub, "SELECT * FROM public_tbl;");
    ASSERT_TRUE(rpc(0x02, q_pub, rop, rp));
    EXPECT_EQ(rop, 0xFF);
    ASSERT_GE(rp.size(), 4u);
    EXPECT_EQ(read_i32_be(rp.data()), static_cast<int32_t>(ErrorCode::PermissionDenied));

    // 3. Invalid credentials fail without closing socket
    std::vector<uint8_t> bad_auth;
    put_str(bad_auth, "reader");
    put_str(bad_auth, "wrong");
    ASSERT_TRUE(rpc(0x05, bad_auth, rop, rp));
    EXPECT_EQ(rop, 0xFF);
    EXPECT_EQ(read_i32_be(rp.data()), static_cast<int32_t>(ErrorCode::PermissionDenied));

    // 4. Valid DB viewer auth succeeds
    std::vector<uint8_t> good_auth;
    put_str(good_auth, "reader");
    put_str(good_auth, "pw123");
    ASSERT_TRUE(rpc(0x05, good_auth, rop, rp));
    EXPECT_EQ(rop, 0x84); // AUTH_OK

    // 5. SELECT on allowed table succeeds
    ASSERT_TRUE(rpc(0x02, q_pub, rop, rp));
    EXPECT_EQ(rop, 0x82); // RESULT_SET

    // 6. SELECT on disallowed table fails
    std::vector<uint8_t> q_sec;
    put_str(q_sec, "SELECT * FROM secret_tbl;");
    ASSERT_TRUE(rpc(0x02, q_sec, rop, rp));
    EXPECT_EQ(rop, 0xFF);
    EXPECT_EQ(read_i32_be(rp.data()), static_cast<int32_t>(ErrorCode::PermissionDenied));

    // 7. INSERT as viewer fails
    std::vector<uint8_t> q_ins;
    put_str(q_ins, "INSERT INTO public_tbl VALUES (2, 'nope');");
    ASSERT_TRUE(rpc(0x02, q_ins, rop, rp));
    EXPECT_EQ(rop, 0xFF);
    EXPECT_EQ(read_i32_be(rp.data()), static_cast<int32_t>(ErrorCode::PermissionDenied));

    ::close(fd);
    srv.stop();
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
}

TEST(SqlIntegration, Phase10NativeWireServerFailClosedNonLoopbackAndTlsWithoutOpenSSL)
{
    EXPECT_TRUE(server::is_loopback_host("127.0.0.1"));
    EXPECT_TRUE(server::is_loopback_host("::1"));
    EXPECT_TRUE(server::is_loopback_host("localhost"));
    EXPECT_FALSE(server::is_loopback_host("0.0.0.0"));
    EXPECT_FALSE(server::is_loopback_host("192.168.1.10"));

#if !defined(TDB_WITH_OPENSSL)
    const auto path = temp_db_path("phase10_wire_tls");
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
    auto db_res = Database::open(path);
    ASSERT_TRUE(db_res.has_value()) << db_res.error().message;
    auto shared_db = std::shared_ptr<Database>(std::move(*db_res));

    server::WireServerConfig cfg{};
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.require_tls = true;
    server::WireServer srv(shared_db, cfg);
    auto sr = srv.start();
    EXPECT_FALSE(sr.has_value());
    EXPECT_EQ(sr.error().code, ErrorCode::InvalidArgument);

    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::path(path.string() + ".wal"));
#endif
}

TEST(SqlIntegration, Phase10OnlineBackupToSingleFilePlainAndEncrypted)
{
    for (const std::string& enc_key : {std::string(""), std::string("backup-secret-256")}) {
        const std::string label = enc_key.empty() ? "plain" : "enc";
        const auto src_path = temp_db_path("phase10_bkp_src_" + label);
        const auto dst_path = temp_db_path("phase10_bkp_dst_" + label);
        std::filesystem::remove(src_path);
        std::filesystem::remove(std::filesystem::path(src_path.string() + ".wal"));
        std::filesystem::remove(dst_path);
        std::filesystem::remove(std::filesystem::path(dst_path.string() + ".wal"));

        {
            Config cfg{};
            cfg.encryption_key = enc_key;
            auto db_res = Database::open(src_path, cfg);
            ASSERT_TRUE(db_res.has_value()) << label << ": " << db_res.error().message;
            Database& db = **db_res;

            ASSERT_TRUE(db.execute("CREATE TABLE accounts (id INT PRIMARY KEY, bal INT);")
                            .has_value());
            ASSERT_TRUE(db.execute("INSERT INTO accounts VALUES (1, 100), (2, 250);").has_value());

            // Non-admin roles must be rejected
            auto sess = db.create_session();
            AuthPrincipal editor;
            editor.username = "ed";
            editor.role = UserRole::Editor;
            sess->set_principal(editor);
            auto denied = sess->execute("BACKUP TO '" + dst_path.string() + "';");
            ASSERT_FALSE(denied.has_value()) << label;
            EXPECT_EQ(denied.error().code, ErrorCode::PermissionDenied) << label;

            // Admin BACKUP TO succeeds while source DB remains open
            auto ok = db.execute("BACKUP TO '" + dst_path.string() + "';");
            ASSERT_TRUE(ok.has_value()) << label << ": " << ok.error().message;

            // Subsequent mutation to source does not affect snapshot backup
            ASSERT_TRUE(db.execute("INSERT INTO accounts VALUES (3, 999);").has_value());
        }

        EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(dst_path.string() + ".wal")));
        {
            Config rcfg{};
            rcfg.encryption_key = enc_key;
            auto bkp = Database::open(dst_path, rcfg);
            ASSERT_TRUE(bkp.has_value()) << label << ": " << bkp.error().message;
            auto q = (*bkp)->execute("SELECT id, bal FROM accounts ORDER BY id ASC;");
            ASSERT_TRUE(q.has_value()) << label << ": " << q.error().message;
            ASSERT_EQ(q->rows.size(), 2u) << label;
            EXPECT_EQ(std::get<int64_t>(q->rows[0][1]), 100);
            EXPECT_EQ(std::get<int64_t>(q->rows[1][1]), 250);
        }

        std::filesystem::remove(src_path);
        std::filesystem::remove(std::filesystem::path(src_path.string() + ".wal"));
        std::filesystem::remove(dst_path);
        std::filesystem::remove(std::filesystem::path(dst_path.string() + ".wal"));
    }
}
