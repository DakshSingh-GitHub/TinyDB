#include <gtest/gtest.h>

#include "tinydb/query/parser.hpp"

using namespace tinydb;
using namespace tinydb::query;

TEST(Parser, CreateTableAndIndex)
{
    auto stmts = Parser::parse_sql(
        "create table users (id INT PRIMARY KEY, name VARCHAR(64) NOT NULL, score DOUBLE, active BOOL);"
        "CREATE INDEX idx_name ON users (name);"
        "DROP TABLE IF EXISTS old_users;");
    ASSERT_TRUE(stmts.has_value()) << stmts.error().message;
    ASSERT_EQ(stmts->size(), 3U);

    const auto* ct = std::get_if<CreateTableStmt>(&(*stmts)[0]);
    ASSERT_NE(ct, nullptr);
    EXPECT_EQ(ct->table_name, "users");
    ASSERT_EQ(ct->columns.size(), 4U);
    EXPECT_EQ(ct->columns[0].name, "id");
    EXPECT_EQ(ct->columns[0].type, DataType::INT64);
    EXPECT_TRUE(ct->columns[0].primary_key);
    EXPECT_FALSE(ct->columns[0].nullable);
    EXPECT_EQ(ct->columns[1].type, DataType::VARCHAR);
    EXPECT_FALSE(ct->columns[1].nullable);
    EXPECT_EQ(ct->columns[2].type, DataType::DOUBLE);
    EXPECT_EQ(ct->columns[3].type, DataType::BOOL);

    const auto* ci = std::get_if<CreateIndexStmt>(&(*stmts)[1]);
    ASSERT_NE(ci, nullptr);
    EXPECT_EQ(ci->index_name, "idx_name");
    EXPECT_EQ(ci->table_name, "users");
    EXPECT_EQ(ci->column_name, "name");

    const auto* dt = std::get_if<DropTableStmt>(&(*stmts)[2]);
    ASSERT_NE(dt, nullptr);
    EXPECT_TRUE(dt->if_exists);
    EXPECT_EQ(dt->table_name, "old_users");
}

TEST(Parser, SelectWithWherePrecedenceOrderLimit)
{
    auto stmt = Parser::parse_single(
        "SELECT id, name, score * 2 + 1 AS doubled FROM users "
        "WHERE active = true AND (score >= 10.5 OR NOT id = 0) "
        "ORDER BY score DESC, id ASC LIMIT 5;");
    ASSERT_TRUE(stmt.has_value()) << stmt.error().message;

    const auto* sel = std::get_if<SelectStmt>(&*stmt);
    ASSERT_NE(sel, nullptr);
    EXPECT_EQ(sel->table_name, "users");
    ASSERT_EQ(sel->select_list.size(), 3U);
    EXPECT_EQ(sel->select_list[2].alias, "doubled");
    ASSERT_NE(sel->where_clause, nullptr);
    ASSERT_EQ(sel->order_by.size(), 2U);
    EXPECT_EQ(sel->order_by[0].column_name, "score");
    EXPECT_FALSE(sel->order_by[0].ascending);
    EXPECT_EQ(sel->order_by[1].column_name, "id");
    EXPECT_TRUE(sel->order_by[1].ascending);
    ASSERT_TRUE(sel->limit.has_value());
    EXPECT_EQ(*sel->limit, 5U);
}

TEST(Parser, DmlAndTclStatements)
{
    auto stmts = Parser::parse_sql(
        "BEGIN;"
        "INSERT INTO items (id, label) VALUES (1, 'it''s fine'), (2, NULL);"
        "UPDATE items SET label = 'updated' WHERE id = 1;"
        "DELETE FROM items WHERE id != 1;"
        "ROLLBACK;"
        "COMMIT;");
    ASSERT_TRUE(stmts.has_value()) << stmts.error().message;
    ASSERT_EQ(stmts->size(), 6U);
    EXPECT_TRUE(std::holds_alternative<BeginStmt>((*stmts)[0]));
    EXPECT_TRUE(std::holds_alternative<InsertStmt>((*stmts)[1]));
    EXPECT_TRUE(std::holds_alternative<UpdateStmt>((*stmts)[2]));
    EXPECT_TRUE(std::holds_alternative<DeleteStmt>((*stmts)[3]));
    EXPECT_TRUE(std::holds_alternative<RollbackStmt>((*stmts)[4]));
    EXPECT_TRUE(std::holds_alternative<CommitStmt>((*stmts)[5]));

    const auto& ins = std::get<InsertStmt>((*stmts)[1]);
    EXPECT_EQ(ins.rows.size(), 2U);
    const auto& lit = std::get<LiteralExpr>(ins.rows[0][1]->node);
    EXPECT_EQ(std::get<std::string>(lit.value), "it's fine");
}

TEST(Parser, RejectsSyntaxErrors)
{
    auto bad1 = Parser::parse_single("SELECT FROM users;");
    ASSERT_FALSE(bad1.has_value());
    EXPECT_EQ(bad1.error().code, ErrorCode::SyntaxError);

    auto bad2 = Parser::parse_single("SELECT 'unterminated FROM users;");
    ASSERT_FALSE(bad2.has_value());
    EXPECT_EQ(bad2.error().code, ErrorCode::SyntaxError);
}

TEST(Parser, RejectsExcessiveExpressionNestingDepth)
{
    const std::size_t over_limit = Parser::MAX_EXPR_DEPTH + 10;

    // Deeply nested parentheses
    std::string nested_parens = "SELECT ";
    nested_parens.append(over_limit, '(');
    nested_parens += "1";
    nested_parens.append(over_limit, ')');
    nested_parens += " FROM users;";
    auto res_parens = Parser::parse_single(nested_parens);
    ASSERT_FALSE(res_parens.has_value());
    EXPECT_EQ(res_parens.error().code, ErrorCode::SyntaxError);

    // Deeply nested NOT operators
    std::string nested_not = "SELECT * FROM users WHERE ";
    for (std::size_t i = 0; i < over_limit; ++i) {
        nested_not += "NOT ";
    }
    nested_not += "true;";
    auto res_not = Parser::parse_single(nested_not);
    ASSERT_FALSE(res_not.has_value());
    EXPECT_EQ(res_not.error().code, ErrorCode::SyntaxError);

    // Deeply nested unary operators
    std::string nested_unary = "SELECT ";
    nested_unary.append(over_limit, '-');
    nested_unary += "1 FROM users;";
    auto res_unary = Parser::parse_single(nested_unary);
    ASSERT_FALSE(res_unary.has_value());
    EXPECT_EQ(res_unary.error().code, ErrorCode::SyntaxError);

    // Moderate nesting within limit still succeeds
    constexpr std::size_t kSafeDepth = 50;
    std::string safe_parens = "SELECT ";
    safe_parens.append(kSafeDepth, '(');
    safe_parens += "1";
    safe_parens.append(kSafeDepth, ')');
    safe_parens += " FROM users;";
    auto res_safe = Parser::parse_single(safe_parens);
    ASSERT_TRUE(res_safe.has_value()) << res_safe.error().message;
}
