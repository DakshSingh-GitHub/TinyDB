#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/index/bplus_tree.hpp"
#include "tinydb/query/ast.hpp"
#include "tinydb/query/catalog.hpp"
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

struct ExecutionContext {
    storage::BufferPool* buffer_pool{nullptr};
    Catalog* catalog{nullptr};
    transaction::TransactionManager* txn_manager{nullptr};
    transaction::Transaction* txn{nullptr};
    transaction::Snapshot snapshot{};
};

[[nodiscard]] Result<Value> evaluate_expr(const Expr& expr, const TableInfo* schema,
                                          const Tuple* tuple);

// Volcano pull-based iterator interface.
class Executor {
public:
    virtual ~Executor() = default;

    [[nodiscard]] virtual Result<void> init() = 0;
    [[nodiscard]] virtual Result<std::optional<Tuple>> next() = 0;
    [[nodiscard]] virtual const std::vector<std::string>& output_columns() const = 0;
    [[nodiscard]] virtual RID last_rid() const noexcept { return RID{}; }
};

class SeqScanExecutor : public Executor {
public:
    SeqScanExecutor(ExecutionContext ctx, std::shared_ptr<const TableInfo> table);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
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
                      bool low_inclusive, bool high_inclusive);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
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
    std::vector<std::string> columns_;
    std::unique_ptr<index::BPlusTree> tree_;
    index::BPlusTree::RangeIterator iter_;
    RID last_rid_{};
};

class FilterExecutor : public Executor {
public:
    FilterExecutor(std::unique_ptr<Executor> child, std::shared_ptr<const TableInfo> schema,
                   const Expr* predicate);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return child_->output_columns();
    }
    [[nodiscard]] RID last_rid() const noexcept override { return child_->last_rid(); }

private:
    std::unique_ptr<Executor> child_;
    std::shared_ptr<const TableInfo> schema_;
    const Expr* predicate_;
};

class ProjectExecutor : public Executor {
public:
    ProjectExecutor(std::unique_ptr<Executor> child, std::shared_ptr<const TableInfo> schema,
                    const std::vector<SelectItem>& select_list);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return columns_;
    }

private:
    std::unique_ptr<Executor> child_;
    std::shared_ptr<const TableInfo> schema_;
    const std::vector<SelectItem>& select_list_;
    std::vector<std::string> columns_;
};

class SortExecutor : public Executor {
public:
    SortExecutor(std::unique_ptr<Executor> child, std::shared_ptr<const TableInfo> schema,
                 std::vector<OrderByItem> order_by);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return child_->output_columns();
    }

private:
    std::unique_ptr<Executor> child_;
    std::shared_ptr<const TableInfo> schema_;
    std::vector<OrderByItem> order_by_;
    std::vector<std::pair<std::size_t, bool>> sort_keys_;
    std::vector<Tuple> sorted_rows_;
    std::size_t cursor_{0};
};

class LimitExecutor : public Executor {
public:
    LimitExecutor(std::unique_ptr<Executor> child, uint64_t limit);

    [[nodiscard]] Result<void> init() override;
    [[nodiscard]] Result<std::optional<Tuple>> next() override;
    [[nodiscard]] const std::vector<std::string>& output_columns() const override
    {
        return child_->output_columns();
    }

private:
    std::unique_ptr<Executor> child_;
    uint64_t limit_{0};
    uint64_t emitted_{0};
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

private:
    ExecutionContext ctx_;
    std::shared_ptr<TableInfo> table_;
    const InsertStmt& stmt_;
    std::vector<std::string> columns_;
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

private:
    ExecutionContext ctx_;
    std::shared_ptr<TableInfo> table_;
    std::unique_ptr<Executor> child_;
    const UpdateStmt& stmt_;
    std::vector<std::string> columns_;
    std::vector<std::pair<RID, Tuple>> targets_;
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

private:
    ExecutionContext ctx_;
    std::shared_ptr<TableInfo> table_;
    std::unique_ptr<Executor> child_;
    std::vector<std::string> columns_;
    std::vector<std::pair<RID, Tuple>> targets_;
    uint64_t deleted_count_{0};
    bool done_{false};
};

class QueryEngine {
public:
    QueryEngine(storage::BufferPool* buffer_pool, Catalog* catalog,
                transaction::TransactionManager* txn_manager);

    [[nodiscard]] Result<QueryResult> execute_statement(const Statement& stmt,
                                                        transaction::Transaction* txn);
    [[nodiscard]] Result<std::string> explain_statement(const Statement& stmt) const;

private:
    [[nodiscard]] Result<QueryResult> exec_create_table(const CreateTableStmt& stmt,
                                                        transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_drop_table(const DropTableStmt& stmt,
                                                      transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_create_index(const CreateIndexStmt& stmt,
                                                        transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_insert(const InsertStmt& stmt,
                                                  transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_select(const SelectStmt& stmt,
                                                  transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_update(const UpdateStmt& stmt,
                                                  transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_delete(const DeleteStmt& stmt,
                                                  transaction::Transaction* txn);
    [[nodiscard]] Result<QueryResult> exec_vacuum(const VacuumStmt& stmt);

    std::unique_ptr<Executor> build_scan_executor(ExecutionContext ctx,
                                                  std::shared_ptr<const TableInfo> table,
                                                  const Expr* where_clause, bool& used_index);

    storage::BufferPool* buffer_pool_;
    Catalog* catalog_;
    transaction::TransactionManager* txn_manager_;
};

} // namespace tinydb::query
