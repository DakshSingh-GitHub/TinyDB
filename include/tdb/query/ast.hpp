#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "tdb/common/types.hpp"
#include "tdb/query/catalog.hpp"
#include "tdb/transaction/mvcc.hpp"

namespace tdb::query {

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
    CONCAT,
    LIKE,
    ILIKE,
    NOT_LIKE,
    NOT_ILIKE,
};

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

struct SelectStmt;

struct LiteralExpr {
    Value value;
};

struct ParamExpr {
    uint32_t index{0}; // 0-based parameter index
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

struct OrderByItem {
    std::string column_name;
    bool ascending{true};
    ExprPtr expr; // non-null for general ORDER BY expressions
};

struct WindowSpec {
    std::vector<ExprPtr> partition_by;
    std::vector<OrderByItem> order_by;
};

struct FunctionCallExpr {
    std::string name; // normalized lowercase function name
    std::vector<ExprPtr> args;
    bool distinct{false};
    bool is_star{false};
    std::optional<WindowSpec> window_spec;
};

struct CastExpr {
    ExprPtr expr;
    DataType target_type{DataType::VARCHAR};
    int32_t target_scale{-1};
};

struct CaseWhenBranch {
    ExprPtr when_expr;
    ExprPtr then_expr;
};

struct CaseExpr {
    ExprPtr operand; // nullptr for searched CASE WHEN cond THEN ...
    std::vector<CaseWhenBranch> branches;
    ExprPtr else_expr; // optional
};

struct InListExpr {
    ExprPtr expr;
    std::vector<ExprPtr> list;
    bool negated{false};
};

struct BetweenExpr {
    ExprPtr expr;
    ExprPtr low;
    ExprPtr high;
    bool negated{false};
};

struct SubqueryExpr {
    std::unique_ptr<SelectStmt> subquery;
};

struct InSubqueryExpr {
    ExprPtr expr;
    std::unique_ptr<SelectStmt> subquery;
    bool negated{false};
};

struct ExistsExpr {
    std::unique_ptr<SelectStmt> subquery;
    bool negated{false};
};

struct Expr {
    std::variant<LiteralExpr, ParamExpr, ColumnRefExpr, UnaryExpr, BinaryExpr, FunctionCallExpr,
                 CastExpr, CaseExpr, InListExpr, BetweenExpr, SubqueryExpr, InSubqueryExpr,
                 ExistsExpr>
        node;
};

// ---- SQL Statements ----

struct CreateTableStmt {
    std::string table_name;
    bool if_not_exists{false};
    std::vector<ColumnDef> columns;
    std::vector<std::string> primary_key_columns; // table-level PRIMARY KEY (a, b)
    std::vector<std::string> check_constraints;
    std::vector<ForeignKeyDef> foreign_keys;
};

struct DropTableStmt {
    std::string table_name;
    bool if_exists{false};
};

struct DropIndexStmt {
    std::string index_name;
    bool if_exists{false};
};

struct AlterTableStmt {
    enum class Action : uint8_t {
        ADD_COLUMN,
        DROP_COLUMN,
        RENAME_COLUMN,
        RENAME_TABLE,
    };
    std::string table_name;
    Action action{Action::ADD_COLUMN};
    ColumnDef new_column;
    std::string column_name;
    std::string new_name;
};

struct CreateIndexStmt {
    std::string index_name;
    std::string table_name;
    std::string column_name;
    bool unique{false};
    bool is_fulltext{false};
    std::vector<std::string> column_names; // populated for composite indexes
};

struct CreateTriggerStmt {
    std::string trigger_name;
    TriggerTiming timing{TriggerTiming::BEFORE};
    TriggerEvent event{TriggerEvent::INSERT};
    std::string table_name;
    std::string body_sql;
};

struct DropTriggerStmt {
    std::string trigger_name;
    bool if_exists{false};
};

struct Assignment {
    std::string column_name;
    ExprPtr value;
};

struct SelectItem {
    bool is_star{false};
    ExprPtr expr;
    std::optional<std::string> alias;
    std::string star_table; // non-empty for SELECT t.*
};

struct OnConflictClause {
    enum class Action : uint8_t {
        NONE,
        DO_NOTHING,
        DO_UPDATE,
    };
    Action action{Action::NONE};
    std::vector<std::string> conflict_columns;
    std::vector<Assignment> update_assignments;
};

struct InsertStmt {
    std::string table_name;
    std::vector<std::string> columns; // Empty means all columns in schema order
    std::vector<std::vector<ExprPtr>> rows;
    OnConflictClause on_conflict;
    std::vector<SelectItem> returning;
};

enum class JoinType : uint8_t {
    INNER,
    LEFT,
    RIGHT,
    CROSS,
};

struct TableRef {
    std::string table_name;
    std::unique_ptr<SelectStmt> subquery; // non-null for derived table FROM (SELECT ...) AS alias
    std::string alias;
};

struct JoinClause {
    JoinType type{JoinType::INNER};
    TableRef right;
    ExprPtr on_condition;
};

enum class SetOpKind : uint8_t {
    UNION,
    UNION_ALL,
    INTERSECT,
    INTERSECT_ALL,
    EXCEPT,
    EXCEPT_ALL,
};

struct SetOpClause {
    SetOpKind op{SetOpKind::UNION};
    std::unique_ptr<SelectStmt> rhs;
};

struct CteDef {
    std::string name;
    std::unique_ptr<SelectStmt> query;
};

struct SelectStmt {
    std::vector<CteDef> ctes;
    bool distinct{false};
    std::vector<SelectItem> select_list;
    std::string table_name; // primary FROM table name (empty if no FROM or derived table)
    std::optional<TableRef> from_table;
    std::vector<JoinClause> joins;
    ExprPtr where_clause;
    std::vector<ExprPtr> group_by;
    ExprPtr having_clause;
    std::vector<SetOpClause> set_ops;
    std::vector<OrderByItem> order_by;
    std::optional<uint64_t> limit;
    std::optional<uint64_t> offset;
};

struct CreateViewStmt {
    std::string view_name;
    std::string select_sql;
    bool or_replace{false};
    bool if_not_exists{false};
};

struct DropViewStmt {
    std::string view_name;
    bool if_exists{false};
};

struct UpdateStmt {
    std::string table_name;
    std::vector<Assignment> assignments;
    ExprPtr where_clause;
    std::vector<SelectItem> returning;
};

struct DeleteStmt {
    std::string table_name;
    ExprPtr where_clause;
    std::vector<SelectItem> returning;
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
    bool full{false};
};
struct AnalyzeStmt {
    std::optional<std::string> table_name;
};
struct BackupStmt {
    std::string dest_path;
};

using Statement =
    std::variant<CreateTableStmt, DropTableStmt, DropIndexStmt, AlterTableStmt, CreateIndexStmt,
                 CreateViewStmt, DropViewStmt, CreateTriggerStmt, DropTriggerStmt, InsertStmt,
                 SelectStmt, UpdateStmt, DeleteStmt, BeginStmt, CommitStmt, RollbackStmt,
                 SavepointStmt, ReleaseSavepointStmt, RollbackToSavepointStmt,
                 PrepareTransactionStmt, CommitPreparedStmt, RollbackPreparedStmt,
                 SetIsolationLevelStmt, VacuumStmt, AnalyzeStmt, BackupStmt>;

} // namespace tdb::query
