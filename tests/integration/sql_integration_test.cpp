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
