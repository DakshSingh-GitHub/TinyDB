#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "tinydb/common/config.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/query/catalog.hpp"
#include "tinydb/query/executor.hpp"
#include "tinydb/storage/buffer_pool.hpp"
#include "tinydb/storage/disk_manager.hpp"
#include "tinydb/transaction/transaction_manager.hpp"
#include "tinydb/transaction/wal_manager.hpp"

namespace tinydb {

using QueryResult = query::QueryResult;
using TableInfo = query::TableInfo;
using ColumnDef = query::ColumnDef;
using IndexInfo = query::IndexInfo;
using RecoveryStats = transaction::RecoveryStats;

struct DatabaseStats {
    std::filesystem::path db_path;
    PageID num_pages{0};
    uint64_t wal_bytes{0};
    std::size_t table_count{0};
    std::size_t buffer_pool_size{0};
    uint64_t buffer_hits{0};
    uint64_t buffer_misses{0};
    uint64_t buffer_evictions{0};
    uint64_t pages_read{0};
    uint64_t pages_written{0};
    bool in_transaction{false};
    RecoveryStats last_recovery{};
};

class Database {
public:
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    Database(Database&&) = delete;
    Database& operator=(Database&&) = delete;

    [[nodiscard]] static Result<std::unique_ptr<Database>> open(
        const std::filesystem::path& db_path, Config cfg = {});

    [[nodiscard]] Result<QueryResult> execute(std::string_view sql);
    [[nodiscard]] Result<std::string> explain(std::string_view sql) const;
    [[nodiscard]] Result<void> checkpoint();

    [[nodiscard]] DatabaseStats stats() const;
    [[nodiscard]] std::vector<std::string> list_tables() const;
    [[nodiscard]] std::optional<TableInfo> table_schema(std::string_view table_name) const;
    [[nodiscard]] bool in_transaction() const noexcept { return active_txn_ != nullptr; }

    // Internal accessors for advanced diagnostics / crash-recovery testing.
    [[nodiscard]] storage::DiskManager* disk_manager() noexcept { return disk_manager_.get(); }
    [[nodiscard]] storage::BufferPool* buffer_pool() noexcept { return buffer_pool_.get(); }
    [[nodiscard]] transaction::WALManager* wal_manager() noexcept { return wal_manager_.get(); }
    [[nodiscard]] transaction::TransactionManager* transaction_manager() noexcept
    {
        return txn_manager_.get();
    }

    // Simulates an abrupt process crash by suppressing destructor checkpoint/flush.
    void simulate_crash() noexcept { crashed_ = true; }

private:
    Database() = default;

    std::unique_ptr<storage::DiskManager> disk_manager_;
    std::unique_ptr<transaction::WALManager> wal_manager_;
    std::unique_ptr<storage::BufferPool> buffer_pool_;
    std::unique_ptr<transaction::TransactionManager> txn_manager_;
    std::unique_ptr<query::Catalog> catalog_;
    std::unique_ptr<query::QueryEngine> query_engine_;

    transaction::Transaction* active_txn_{nullptr};
    RecoveryStats last_recovery_{};
    bool crashed_{false};
    mutable std::mutex mutex_;
};

} // namespace tinydb
