#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "tinydb/common/types.hpp"
#include "tinydb/query/catalog.hpp"
#include "tinydb/transaction/mvcc.hpp"

namespace tinydb::query {

enum class UnaryOp : uint8_t {
    NOT,
    NEGATE,
    PLUS,
    IS_NULL,
    IS_NOT_NULL,
};

enum class BinaryOp : uint8_t {
    EQ,
    NEQ,
    LT,
    LTE,
    GT,
    GTE,
    AND,
    OR,
    ADD,
    SUB,
    MUL,
    DIV,
    MOD,
};

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

struct LiteralExpr {
    Value value;
};

struct ColumnRefExpr {
    std::string table_name;
    std::string column_name;
};

struct UnaryExpr {
    UnaryOp op;
    ExprPtr operand;
};

struct BinaryExpr {
    BinaryOp op;
    ExprPtr left;
    ExprPtr right;
};

struct Expr {
    std::variant<LiteralExpr, ColumnRefExpr, UnaryExpr, BinaryExpr> node;
};

// ---- SQL Statements ----

struct CreateTableStmt {
    std::string table_name;
    bool if_not_exists{false};
    std::vector<ColumnDef> columns;
};

struct DropTableStmt {
    std::string table_name;
    bool if_exists{false};
};

struct CreateIndexStmt {
    std::string index_name;
    std::string table_name;
    std::string column_name;
    bool unique{false};
};

struct InsertStmt {
    std::string table_name;
    std::vector<std::string> columns; // Empty means all columns in schema order
    std::vector<std::vector<ExprPtr>> rows;
};

struct SelectItem {
    bool is_star{false};
    ExprPtr expr;
    std::optional<std::string> alias;
};

struct OrderByItem {
    std::string column_name;
    bool ascending{true};
};

struct SelectStmt {
    std::vector<SelectItem> select_list;
    std::string table_name;
    ExprPtr where_clause;
    std::vector<OrderByItem> order_by;
    std::optional<uint64_t> limit;
};

struct Assignment {
    std::string column_name;
    ExprPtr value;
};

struct UpdateStmt {
    std::string table_name;
    std::vector<Assignment> assignments;
    ExprPtr where_clause;
};

struct DeleteStmt {
    std::string table_name;
    ExprPtr where_clause;
};

struct BeginStmt {
    std::optional<transaction::IsolationLevel> isolation_level;
};
struct CommitStmt {};
struct RollbackStmt {};
struct SavepointStmt {
    std::string name;
};
struct ReleaseSavepointStmt {
    std::string name;
};
struct RollbackToSavepointStmt {
    std::string name;
};
struct PrepareTransactionStmt {
    std::string gid;
};
struct CommitPreparedStmt {
    std::string gid;
};
struct RollbackPreparedStmt {
    std::string gid;
};
struct SetIsolationLevelStmt {
    transaction::IsolationLevel isolation_level{transaction::IsolationLevel::READ_COMMITTED};
};
struct VacuumStmt {
    std::optional<std::string> table_name;
};

using Statement =
    std::variant<CreateTableStmt, DropTableStmt, CreateIndexStmt, InsertStmt, SelectStmt,
                 UpdateStmt, DeleteStmt, BeginStmt, CommitStmt, RollbackStmt, SavepointStmt,
                 ReleaseSavepointStmt, RollbackToSavepointStmt, PrepareTransactionStmt,
                 CommitPreparedStmt, RollbackPreparedStmt, SetIsolationLevelStmt, VacuumStmt>;

} // namespace tinydb::query
