#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/index/bplus_tree.hpp"
#include "tinydb/query/ast.hpp"
#include "tinydb/query/catalog.hpp"
#include "tinydb/query/statistics.hpp"
#include "tinydb/storage/buffer_pool.hpp"
#include "tinydb/transaction/mvcc.hpp"
#include "tinydb/transaction/transaction_manager.hpp"

namespace tinydb::query {

struct QueryResult {
    std::vector<std::string> columns;
    std::vector<Tuple> rows;
    uint64_t affected_rows{0};
    std::string message;
    bool used_index{false};
    double elapsed_ms{0.0};
};

struct OuterRowContext {
    const TableInfo* schema{nullptr};
    const Tuple* tuple{nullptr};
    const OuterRowContext* parent{nullptr};
};

using SubqueryEvaluator =
    std::function<Result<QueryResult>(const SelectStmt&, const OuterRowContext*)>;

using TriggerRunner = std::function<Result<void>(
    TriggerTiming, TriggerEvent, const TableInfo&, const Tuple* old_row, const Tuple* new_row)>;

struct ExecutionContext {
    storage::BufferPool* buffer_pool{nullptr};
    Catalog* catalog{nullptr};
    transaction::TransactionManager* txn_manager{nullptr};
    transaction::Transaction* txn{nullptr};
    transaction::Snapshot snapshot{};
    const std::vector<Value>* params{nullptr};
    const SubqueryEvaluator* subquery_eval{nullptr};
    const OuterRowContext* outer_ctx{nullptr};
    const TriggerRunner* trigger_runner{nullptr};
    std::size_t work_mem_bytes{4 * 1024 * 1024};
    std::filesystem::path temp_dir{};
};

[[nodiscard]] Result<Value> evaluate_expr(const Expr& expr, const TableInfo* schema,
                                          const Tuple* tuple,
                                          const std::vector<Value>* params = nullptr,
                                          const SubqueryEvaluator* subquery_eval = nullptr,
                                          const OuterRowContext* outer_ctx = nullptr);

// Volcano pull-based iterator interface.
class Executor {
public:
    virtual ~Executor() = default;

    [[nodiscard]] virtual Result<void> init() = 0;
    [[nodiscard]] virtual Result<std::optional<Tuple>> next() = 0;
    // Populates `out` in-place (reusing its heap capacity). Returns true if a row was produced,
    // false at EOF. Default delegates to next() so non-hot executors require zero changes.
    [[nodiscard]] virtual Result<bool> next_into(Tuple& out);
    [[nodiscard]] virtual const std::vector<std::string>& output_columns() const = 0;
    [[nodiscard]] virtual RID last_rid() const noexcept { return RID{}; }
};

struct CompiledSelectPlan {
    uint64_t catalog_epoch{0};
    std::shared_ptr<const TableInfo> table;
    std::size_t index_pos{0};
    std::vector<std::size_t> projected_col_indices;
    std::vector<std::string> output_columns;
    bool is_simple_pk_or_index_point_lookup{false};
    int32_t lookup_param_index{-1};
};

class SeqScanExecutor : public Executor {
public:
    SeqScanExecutor(ExecutionContext ctx, std::shared_ptr<const TableInfo> table);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] Result<bool> next_into(Tuple& out) override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }
    [[nodiscard]] RID last_rid() const noexcept override { return last_rid_; }

private:
    ExecutionContext ctx_;
    std::shared_ptr<const TableInfo> table_;
    std::vector<std::string> columns_;
    PageID current_page_id_{INVALID_PAGE_ID};
    SlotID current_slot_{0};
    RID last_rid_{};
};

class IndexScanExecutor : public Executor {
public:
    IndexScanExecutor(ExecutionContext ctx, std::shared_ptr<const TableInfo> table,
                      IndexInfo index_info, std::optional<Value> low, std::optional<Value> high,
                      bool low_inclusive, bool high_inclusive, bool descending = false);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] Result<bool> next_into(Tuple& out) override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }
    [[nodiscard]] RID last_rid() const noexcept override { return last_rid_; }

private:
    ExecutionContext ctx_;
    std::shared_ptr<const TableInfo> table_;
    IndexInfo index_info_;
    std::optional<Value> low_;
    std::optional<Value> high_;
    bool low_inclusive_{true};
    bool high_inclusive_{true};
    bool descending_{false};
    std::vector<std::string> columns_;
    std::unique_ptr<index::BPlusTree> tree_;
    index::BPlusTree::RangeIterator iter_;
    RID last_rid_{};
};

class IndexOnlyScanExecutor : public Executor {
public:
    IndexOnlyScanExecutor(ExecutionContext ctx, std::shared_ptr<const TableInfo> table,
                          IndexInfo index_info, std::optional<Value> low, std::optional<Value> high,
                          bool low_inclusive, bool high_inclusive, bool descending = false);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] Result<bool> next_into(Tuple& out) override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }
    [[nodiscard]] RID last_rid() const noexcept override { return last_rid_; }

private:
    ExecutionContext ctx_;
    std::shared_ptr<const TableInfo> table_;
    IndexInfo index_info_;
    std::optional<Value> low_;
    std::optional<Value> high_;
    bool low_inclusive_{true};
    bool high_inclusive_{true};
    bool descending_{false};
    std::vector<std::string> columns_;
    std::unique_ptr<index::BPlusTree> tree_;
    index::BPlusTree::RangeIterator iter_;
    RID last_rid_{};
};

class FilterExecutor : public Executor {
public:
    FilterExecutor(std::unique_ptr<Executor> child, std::shared_ptr<const TableInfo> schema,
                   const Expr* predicate, const std::vector<Value>* params = nullptr,
                   const SubqueryEvaluator* subquery_eval = nullptr,
                   const OuterRowContext* outer_ctx = nullptr);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] Result<bool> next_into(Tuple& out) override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return child_->output_columns();
    }
    [[nodiscard]] RID last_rid() const noexcept override { return child_->last_rid(); }

private:
    std::unique_ptr<Executor> child_;
    std::shared_ptr<const TableInfo> schema_;
    const Expr* predicate_;
    const std::vector<Value>* params_{nullptr};
    const SubqueryEvaluator* subquery_eval_{nullptr};
    const OuterRowContext* outer_ctx_{nullptr};
};

class ProjectExecutor : public Executor {
public:
    ProjectExecutor(std::unique_ptr<Executor> child, std::shared_ptr<const TableInfo> schema,
                    const std::vector<SelectItem>& select_list,
                    const std::vector<Value>* params = nullptr,
                    const SubqueryEvaluator* subquery_eval = nullptr,
                    const OuterRowContext* outer_ctx = nullptr);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] Result<bool> next_into(Tuple& out) override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }

private:
    std::unique_ptr<Executor> child_;
    std::shared_ptr<const TableInfo> schema_;
    const std::vector<SelectItem>& select_list_;
    const std::vector<Value>* params_{nullptr};
    const SubqueryEvaluator* subquery_eval_{nullptr};
    const OuterRowContext* outer_ctx_{nullptr};
    std::vector<std::string> columns_;
    Tuple child_buf_;
};

class SortExecutor : public Executor {
public:
    SortExecutor(std::unique_ptr<Executor> child, std::shared_ptr<const TableInfo> schema,
                 const std::vector<OrderByItem>* order_by,
                 const std::vector<Value>* params = nullptr,
                 const SubqueryEvaluator* subquery_eval = nullptr,
                 const std::vector<SelectItem>* select_aliases = nullptr,
                 std::size_t work_mem_bytes = 4 * 1024 * 1024,
                 std::filesystem::path temp_dir = {});
    ~SortExecutor() override;

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return child_->output_columns();
    }

private:
    struct ExternalMergeState;
    void cleanup_runs() noexcept;

    std::unique_ptr<Executor> child_;
    std::shared_ptr<const TableInfo> schema_;
    const std::vector<OrderByItem>* order_by_{nullptr};
    const std::vector<Value>* params_{nullptr};
    const SubqueryEvaluator* subquery_eval_{nullptr};
    const std::vector<SelectItem>* select_aliases_{nullptr};
    std::size_t work_mem_bytes_{4 * 1024 * 1024};
    std::filesystem::path temp_dir_{};
    std::vector<Tuple> sorted_rows_;
    std::size_t cursor_{0};
    std::unique_ptr<ExternalMergeState> merge_state_;
};

class LimitExecutor : public Executor {
public:
    LimitExecutor(std::unique_ptr<Executor> child, std::optional<uint64_t> limit,
                  uint64_t offset = 0);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] Result<bool> next_into(Tuple& out) override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return child_->output_columns();
    }

private:
    std::unique_ptr<Executor> child_;
    std::optional<uint64_t> limit_;
    uint64_t offset_{0};
    uint64_t skipped_{0};
    uint64_t emitted_{0};
};

class MaterializedScanExecutor : public Executor {
public:
    MaterializedScanExecutor(std::vector<std::string> columns, std::vector<Tuple> rows);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }

private:
    std::vector<std::string> columns_;
    std::vector<Tuple> rows_;
    std::size_t cursor_{0};
};

class DistinctExecutor : public Executor {
public:
    explicit DistinctExecutor(std::unique_ptr<Executor> child);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return child_->output_columns();
    }

private:
    std::unique_ptr<Executor> child_;
    std::vector<Tuple> unique_rows_;
    std::size_t cursor_{0};
};

class SetOpExecutor : public Executor {
public:
    SetOpExecutor(SetOpKind op, std::unique_ptr<Executor> left, std::unique_ptr<Executor> right);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }

private:
    SetOpKind op_;
    std::unique_ptr<Executor> left_;
    std::unique_ptr<Executor> right_;
    std::vector<std::string> columns_;
    std::vector<Tuple> rows_;
    std::size_t cursor_{0};
};

class NestedLoopJoinExecutor : public Executor {
public:
    NestedLoopJoinExecutor(std::unique_ptr<Executor> left, std::unique_ptr<Executor> right,
                           JoinType join_type, std::shared_ptr<const TableInfo> combined_schema,
                           std::size_t left_col_count, std::size_t right_col_count,
                           const Expr* on_condition, const std::vector<Value>* params = nullptr,
                           const SubqueryEvaluator* subquery_eval = nullptr);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }

private:
    std::unique_ptr<Executor> left_;
    std::unique_ptr<Executor> right_;
    JoinType join_type_;
    std::shared_ptr<const TableInfo> combined_schema_;
    std::size_t left_col_count_{0};
    std::size_t right_col_count_{0};
    const Expr* on_condition_{nullptr};
    const std::vector<Value>* params_{nullptr};
    const SubqueryEvaluator* subquery_eval_{nullptr};
    std::vector<std::string> columns_;
    std::vector<Tuple> output_rows_;
    std::size_t cursor_{0};
};

class HashJoinExecutor : public Executor {
public:
    HashJoinExecutor(std::unique_ptr<Executor> left, std::unique_ptr<Executor> right,
                     JoinType join_type, std::shared_ptr<const TableInfo> left_schema,
                     std::shared_ptr<const TableInfo> right_schema,
                     std::shared_ptr<const TableInfo> combined_schema, const Expr* left_key_expr,
                     const Expr* right_key_expr, const Expr* residual_on,
                     const std::vector<Value>* params = nullptr,
                     const SubqueryEvaluator* subquery_eval = nullptr,
                     bool swap_build_probe = false);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }

private:
    std::unique_ptr<Executor> left_;
    std::unique_ptr<Executor> right_;
    JoinType join_type_;
    std::shared_ptr<const TableInfo> left_schema_;
    std::shared_ptr<const TableInfo> right_schema_;
    std::shared_ptr<const TableInfo> combined_schema_;
    const Expr* left_key_expr_{nullptr};
    const Expr* right_key_expr_{nullptr};
    const Expr* residual_on_{nullptr};
    const std::vector<Value>* params_{nullptr};
    const SubqueryEvaluator* subquery_eval_{nullptr};
    bool swap_build_probe_{false};
    std::vector<std::string> columns_;
    std::vector<Tuple> output_rows_;
    std::size_t cursor_{0};
};

class HashAggregateExecutor : public Executor {
public:
    HashAggregateExecutor(std::unique_ptr<Executor> child,
                          std::shared_ptr<const TableInfo> input_schema,
                          const std::vector<ExprPtr>* group_by,
                          std::vector<const FunctionCallExpr*> aggregates,
                          const Expr* having_clause, const std::vector<Value>* params = nullptr,
                          const SubqueryEvaluator* subquery_eval = nullptr);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }
    [[nodiscard]] std::shared_ptr<const TableInfo> output_schema() const { return output_schema_; }

private:
    std::unique_ptr<Executor> child_;
    std::shared_ptr<const TableInfo> input_schema_;
    const std::vector<ExprPtr>* group_by_{nullptr};
    std::vector<const FunctionCallExpr*> aggregates_;
    const Expr* having_clause_{nullptr};
    const std::vector<Value>* params_{nullptr};
    const SubqueryEvaluator* subquery_eval_{nullptr};
    std::shared_ptr<TableInfo> output_schema_;
    std::vector<std::string> columns_;
    std::vector<Tuple> output_rows_;
    std::size_t cursor_{0};
};

class WindowExecutor : public Executor {
public:
    WindowExecutor(std::unique_ptr<Executor> child,
                   std::shared_ptr<const TableInfo> input_schema,
                   std::vector<const Expr*> window_exprs,
                   const std::vector<Value>* params = nullptr,
                   const SubqueryEvaluator* subquery_eval = nullptr);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }
    [[nodiscard]] std::shared_ptr<const TableInfo> output_schema() const { return output_schema_; }

private:
    std::unique_ptr<Executor> child_;
    std::shared_ptr<const TableInfo> input_schema_;
    std::vector<const Expr*> window_exprs_;
    const std::vector<Value>* params_{nullptr};
    const SubqueryEvaluator* subquery_eval_{nullptr};
    std::shared_ptr<TableInfo> output_schema_;
    std::vector<std::string> columns_;
    std::vector<Tuple> output_rows_;
    std::size_t cursor_{0};
};

class InsertExecutor : public Executor {
public:
    InsertExecutor(ExecutionContext ctx, std::shared_ptr<TableInfo> table, const InsertStmt& stmt);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }
    [[nodiscard]] uint64_t affected_rows() const noexcept { return inserted_count_; }
    [[nodiscard]] const std::vector<Tuple>& returning_rows() const noexcept
    {
        return returning_rows_;
    }

private:
    ExecutionContext ctx_;
    std::shared_ptr<TableInfo> table_;
    const InsertStmt& stmt_;
    std::vector<std::string> columns_;
    std::vector<Tuple> returning_rows_;
    uint64_t inserted_count_{0};
    bool done_{false};
};

class UpdateExecutor : public Executor {
public:
    UpdateExecutor(ExecutionContext ctx, std::shared_ptr<TableInfo> table,
                   std::unique_ptr<Executor> child, const UpdateStmt& stmt);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }
    [[nodiscard]] uint64_t affected_rows() const noexcept { return updated_count_; }
    [[nodiscard]] const std::vector<Tuple>& returning_rows() const noexcept
    {
        return returning_rows_;
    }

private:
    ExecutionContext ctx_;
    std::shared_ptr<TableInfo> table_;
    std::unique_ptr<Executor> child_;
    const UpdateStmt& stmt_;
    std::vector<std::string> columns_;
    std::vector<std::pair<RID, Tuple>> targets_;
    std::vector<Tuple> returning_rows_;
    uint64_t updated_count_{0};
    bool done_{false};
};

class DeleteExecutor : public Executor {
public:
    DeleteExecutor(ExecutionContext ctx, std::shared_ptr<TableInfo> table,
                   std::unique_ptr<Executor> child);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }
    [[nodiscard]] uint64_t affected_rows() const noexcept { return deleted_count_; }
    [[nodiscard]] const std::vector<Tuple>& returning_rows() const noexcept
    {
        return returning_rows_;
    }

private:
    ExecutionContext ctx_;
    std::shared_ptr<TableInfo> table_;
    std::unique_ptr<Executor> child_;
    std::vector<std::string> columns_;
    std::vector<std::pair<RID, Tuple>> targets_;
    std::vector<Tuple> returning_rows_;
    uint64_t deleted_count_{0};
    bool done_{false};
};

class QueryEngine {
public:
    QueryEngine(storage::BufferPool* buffer_pool, Catalog* catalog,
                transaction::TransactionManager* txn_manager,
                StatsCatalog* stats_catalog = nullptr,
                std::size_t work_mem_bytes = 4 * 1024 * 1024,
                std::filesystem::path temp_dir = {});

    struct CteEntry {
        std::shared_ptr<const TableInfo> schema;
        std::vector<Tuple> rows;
    };
    using CteMap = std::unordered_map<std::string, CteEntry>;

    struct BuiltSelectPlan {
        std::unique_ptr<Executor> plan;
        bool used_index{false};
        // Holds CTEs & subquery evaluator lifetime when streaming across cursor fetches.
        std::shared_ptr<CteMap> ctes;
        std::shared_ptr<SubqueryEvaluator> subquery_eval;
        std::shared_ptr<std::vector<Value>> owned_params;
        std::shared_ptr<SelectStmt> owned_stmt_keepalive;
        std::vector<std::shared_ptr<void>> keepalives;
    };

    [[nodiscard]] Result<QueryResult> execute_statement(
        const Statement& stmt, transaction::Transaction* txn,
        const std::vector<Value>* params = nullptr,
        const OuterRowContext* outer_ctx = nullptr);
    [[nodiscard]] Result<BuiltSelectPlan> build_select_executor(
        const SelectStmt& stmt, transaction::Transaction* txn,
        const std::vector<Value>* params = nullptr, const CteMap* outer_ctes = nullptr,
        std::vector<std::string>* active_views = nullptr, bool skip_outer_clauses = false,
        bool defer_init = false, const OuterRowContext* outer_ctx = nullptr);
    [[nodiscard]] Result<std::string> explain_statement(const Statement& stmt) const;
    [[nodiscard]] Result<void> load_stats_from_storage();
    [[nodiscard]] Result<void> bulk_load_rows(std::string_view table_name,
                                              const std::vector<Tuple>& rows);
    [[nodiscard]] std::optional<CompiledSelectPlan> try_compile_select_plan(
        const Statement& stmt, uint64_t catalog_epoch) const;
    [[nodiscard]] Result<QueryResult> exec_fast_point_lookup(
        const CompiledSelectPlan& plan, const Value& bound_key,
        transaction::Transaction* txn) const;
    [[nodiscard]] StatsCatalog* stats_catalog() const noexcept { return stats_catalog_; }

private:
    [[nodiscard]] Result<QueryResult> exec_create_table(const CreateTableStmt& stmt,
                                                        transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_drop_table(const DropTableStmt& stmt,
                                                      transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_drop_index(const DropIndexStmt& stmt,
                                                      transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_alter_table(const AlterTableStmt& stmt,
                                                       transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_create_index(const CreateIndexStmt& stmt,
                                                        transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_create_view(const CreateViewStmt& stmt,
                                                       transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_drop_view(const DropViewStmt& stmt,
                                                     transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_create_trigger(const CreateTriggerStmt& stmt,
                                                          transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_drop_trigger(const DropTriggerStmt& stmt,
                                                        transaction::Transaction* txn);
    [[nodiscard]] TriggerRunner make_trigger_runner(transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_insert(const InsertStmt& stmt,
                                                  transaction::Transaction* txn,
                                                  const std::vector<Value>* params,
                                                  const OuterRowContext* outer_ctx = nullptr);
    [[nodiscard]] Result<QueryResult> exec_select(const SelectStmt& stmt,
                                                  transaction::Transaction* txn,
                                                  const std::vector<Value>* params,
                                                  const OuterRowContext* outer_ctx = nullptr);
    [[nodiscard]] Result<QueryResult> exec_update(const UpdateStmt& stmt,
                                                  transaction::Transaction* txn,
                                                  const std::vector<Value>* params,
                                                  const OuterRowContext* outer_ctx = nullptr);
    [[nodiscard]] Result<QueryResult> exec_delete(const DeleteStmt& stmt,
                                                  transaction::Transaction* txn,
                                                  const std::vector<Value>* params,
                                                  const OuterRowContext* outer_ctx = nullptr);
    [[nodiscard]] Result<QueryResult> exec_vacuum(const VacuumStmt& stmt);
    [[nodiscard]] Result<QueryResult> exec_analyze(const AnalyzeStmt& stmt,
                                                   transaction::Transaction* txn);

    [[nodiscard]] Result<QueryResult> exec_select_with_ctes(
        const SelectStmt& stmt, transaction::Transaction* txn, const std::vector<Value>* params,
        const CteMap* outer_ctes, std::vector<std::string>* active_views = nullptr,
        const OuterRowContext* outer_ctx = nullptr);

    std::unique_ptr<Executor> build_scan_executor(
        ExecutionContext ctx, std::shared_ptr<const TableInfo> table, const Expr* where_clause,
        bool& used_index, const std::vector<SelectItem>* select_list = nullptr,
        const std::vector<OrderByItem>* order_by = nullptr,
        std::optional<uint64_t> limit = std::nullopt, bool has_group_by = false,
        bool has_distinct = false, bool* out_order_by_satisfied = nullptr);

    storage::BufferPool* buffer_pool_;
    Catalog* catalog_;
    transaction::TransactionManager* txn_manager_;
    StatsCatalog* stats_catalog_{nullptr};
    std::size_t work_mem_bytes_{4 * 1024 * 1024};
    std::filesystem::path temp_dir_{};
    std::size_t trigger_depth_{0};
};

} // namespace tinydb::query
