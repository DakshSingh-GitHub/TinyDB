#include <filesystem>
#include <string>

#include <gtest/gtest.h>

#include "tinydb/database.hpp"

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
