#include "tinydb/database.hpp"

#include <chrono>

#include "tinydb/query/parser.hpp"

namespace tinydb {

Database::~Database()
{
    if (crashed_) {
        // Intentional abrupt exit without flushing dirty buffers or aborting active txn.
        return;
    }
    if (active_txn_ != nullptr && txn_manager_ != nullptr) {
        (void)txn_manager_->abort(*active_txn_);
        active_txn_ = nullptr;
    }
    if (txn_manager_ != nullptr) {
        (void)txn_manager_->checkpoint();
    }
}

Result<std::unique_ptr<Database>> Database::open(const std::filesystem::path& db_path, Config cfg)
{
    auto dm = storage::DiskManager::open(db_path);
    if (!dm) {
        return std::unexpected(dm.error());
    }

    auto db = std::unique_ptr<Database>(new Database());
    db->disk_manager_ = std::move(*dm);
    db->wal_manager_ =
        std::make_unique<transaction::WALManager>(db->disk_manager_.get(), cfg.sync_on_commit);
    db->buffer_pool_ = std::make_unique<storage::BufferPool>(
        db->disk_manager_.get(), cfg.buffer_pool_size, db->wal_manager_.get());
    db->txn_manager_ = std::make_unique<transaction::TransactionManager>(
        db->buffer_pool_.get(), db->wal_manager_.get());

    // Run ARIES 3-phase crash recovery on startup.
    auto rec_stats = db->txn_manager_->recover();
    if (!rec_stats) {
        return std::unexpected(rec_stats.error());
    }
    db->last_recovery_ = *rec_stats;

    db->catalog_ = std::make_unique<query::Catalog>(db->buffer_pool_.get(), db->txn_manager_.get());
    if (auto load_res = db->catalog_->load(); !load_res) {
        return std::unexpected(load_res.error());
    }

    db->query_engine_ = std::make_unique<query::QueryEngine>(
        db->buffer_pool_.get(), db->catalog_.get(), db->txn_manager_.get());

    return db;
}

Result<QueryResult> Database::execute(std::string_view sql)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto start = std::chrono::steady_clock::now();

    auto stmts = query::Parser::parse_sql(sql);
    if (!stmts) {
        return std::unexpected(stmts.error());
    }
    if (stmts->empty()) {
        QueryResult empty{};
        empty.message = "OK";
        return empty;
    }

    QueryResult last_result{};
    for (const auto& stmt : *stmts) {
        if (std::holds_alternative<query::BeginStmt>(stmt)) {
            if (active_txn_ != nullptr) {
                return make_error(ErrorCode::InvalidArgument,
                                  "A transaction is already active (nested BEGIN not supported)");
            }
            auto txn = txn_manager_->begin();
            if (!txn) {
                return std::unexpected(txn.error());
            }
            active_txn_ = *txn;
            last_result = QueryResult{};
            last_result.message = "Transaction started";
            continue;
        }

        if (std::holds_alternative<query::CommitStmt>(stmt)) {
            if (active_txn_ == nullptr) {
                return make_error(ErrorCode::InvalidArgument, "No active transaction to COMMIT");
            }
            auto res = txn_manager_->commit(*active_txn_);
            active_txn_ = nullptr;
            if (!res) {
                return std::unexpected(res.error());
            }
            last_result = QueryResult{};
            last_result.message = "Transaction committed";
            continue;
        }

        if (std::holds_alternative<query::RollbackStmt>(stmt)) {
            if (active_txn_ == nullptr) {
                return make_error(ErrorCode::InvalidArgument, "No active transaction to ROLLBACK");
            }
            auto res = txn_manager_->abort(*active_txn_);
            active_txn_ = nullptr;
            if (!res) {
                return std::unexpected(res.error());
            }
            if (auto reload_res = catalog_->reload(); !reload_res) {
                return std::unexpected(reload_res.error());
            }
            last_result = QueryResult{};
            last_result.message = "Transaction rolled back";
            continue;
        }

        // Read-only SELECT does not need an implicit write transaction when outside BEGIN.
        const bool is_read_only = std::holds_alternative<query::SelectStmt>(stmt);
        if (active_txn_ != nullptr || is_read_only) {
            auto res = query_engine_->execute_statement(stmt, active_txn_);
            if (!res) {
                return std::unexpected(res.error());
            }
            last_result = std::move(*res);
            continue;
        }

        // Auto-commit implicit transaction for standalone DDL/DML statements.
        auto implicit_txn = txn_manager_->begin();
        if (!implicit_txn) {
            return std::unexpected(implicit_txn.error());
        }
        auto res = query_engine_->execute_statement(stmt, *implicit_txn);
        if (!res) {
            (void)txn_manager_->abort(**implicit_txn);
            (void)catalog_->reload();
            return std::unexpected(res.error());
        }
        if (auto c = txn_manager_->commit(**implicit_txn); !c) {
            return std::unexpected(c.error());
        }
        last_result = std::move(*res);
    }

    const auto end = std::chrono::steady_clock::now();
    last_result.elapsed_ms =
        std::chrono::duration<double, std::milli>(end - start).count();
    return last_result;
}

Result<std::string> Database::explain(std::string_view sql) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto stmts = query::Parser::parse_sql(sql);
    if (!stmts) {
        return std::unexpected(stmts.error());
    }
    if (stmts->empty()) {
        return make_error(ErrorCode::InvalidArgument, "No SQL statement to explain");
    }
    std::string out;
    for (std::size_t i = 0; i < stmts->size(); ++i) {
        auto plan = query_engine_->explain_statement((*stmts)[i]);
        if (!plan) {
            return std::unexpected(plan.error());
        }
        if (i > 0) {
            out.push_back('\n');
        }
        out += *plan;
    }
    return out;
}

Result<void> Database::checkpoint()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return txn_manager_->checkpoint();
}

DatabaseStats Database::stats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    DatabaseStats s{};
    s.db_path = disk_manager_->db_path();
    s.num_pages = disk_manager_->num_pages();
    s.wal_bytes = disk_manager_->wal_size();
    s.table_count = catalog_->table_count();
    s.buffer_pool_size = buffer_pool_->pool_size();
    s.buffer_hits = buffer_pool_->hit_count();
    s.buffer_misses = buffer_pool_->miss_count();
    s.buffer_evictions = buffer_pool_->eviction_count();
    s.pages_read = disk_manager_->pages_read();
    s.pages_written = disk_manager_->pages_written();
    s.in_transaction = (active_txn_ != nullptr);
    s.last_recovery = last_recovery_;
    return s;
}

std::vector<std::string> Database::list_tables() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return catalog_->list_tables();
}

std::optional<TableInfo> Database::table_schema(std::string_view table_name) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto* t = catalog_->get_table(table_name);
    if (t == nullptr) {
        return std::nullopt;
    }
    return *t;
}

} // namespace tinydb
