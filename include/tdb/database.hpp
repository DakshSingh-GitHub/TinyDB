#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "tdb/common/auth.hpp"
#include "tdb/common/config.hpp"
#include "tdb/common/status.hpp"
#include "tdb/common/types.hpp"
#include "tdb/query/catalog.hpp"
#include "tdb/query/executor.hpp"
#include "tdb/storage/buffer_pool.hpp"
#include "tdb/storage/disk_manager.hpp"
#include "tdb/transaction/mvcc.hpp"
#include "tdb/transaction/transaction_manager.hpp"
#include "tdb/transaction/wal_manager.hpp"

namespace tdb {

using QueryResult = query::QueryResult;
using TableInfo = query::TableInfo;
using ColumnDef = query::ColumnDef;
using IndexInfo = query::IndexInfo;
using RecoveryStats = transaction::RecoveryStats;

class Database;

struct PreparedStatementInfo {
    uint64_t id{0};
    uint32_t param_count{0};
};

struct CursorBatch {
    std::vector<std::string> columns; // populated on open
    std::vector<Tuple> rows;
    bool has_more{false};
    bool used_index{false};
    double elapsed_ms{0.0};
};

struct OpenCursorInfo {
    uint64_t cursor_id{0};
    CursorBatch initial_batch;
};

// Independent client session supporting concurrent transactions and MVCC snapshots.
class Session {
public:
    static constexpr std::size_t MAX_OPEN_CURSORS = 32;

    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    [[nodiscard]] Result<void> authenticate(std::string_view username, std::string_view password);
    [[nodiscard]] Result<QueryResult> execute(std::string_view sql);
    [[nodiscard]] Result<PreparedStatementInfo> prepare(std::string_view sql);
    [[nodiscard]] Result<QueryResult> execute_prepared(uint64_t stmt_id,
                                                       std::span<const Value> params);
    [[nodiscard]] Result<void> close_prepared(uint64_t stmt_id);
    [[nodiscard]] Result<OpenCursorInfo> open_cursor(std::string_view sql,
                                                     uint32_t batch_size = 1000);
    [[nodiscard]] Result<OpenCursorInfo> open_cursor_prepared(uint64_t stmt_id,
                                                              std::span<const Value> params,
                                                              uint32_t batch_size = 1000);
    [[nodiscard]] Result<CursorBatch> fetch_cursor(uint64_t cursor_id, uint32_t batch_size = 1000);
    [[nodiscard]] Result<void> close_cursor(uint64_t cursor_id);
    [[nodiscard]] Result<std::string> explain(std::string_view sql) const;
    [[nodiscard]] Result<void> checkpoint();
    [[nodiscard]] const AuthPrincipal& principal() const noexcept { return principal_; }
    [[nodiscard]] AuthPrincipal principal_copy() const
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        return principal_;
    }
    void set_principal(AuthPrincipal principal);
    [[nodiscard]] bool in_transaction() const noexcept;
    [[nodiscard]] transaction::IsolationLevel isolation_level() const noexcept
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        return isolation_level_;
    }

private:
    friend class Database;
    explicit Session(Database* db, std::shared_ptr<std::atomic<bool>> db_alive = {}) noexcept
        : db_(db), db_alive_(std::move(db_alive))
    {}

    struct PreparedEntry {
        std::shared_ptr<query::Statement> stmt;
        uint32_t param_count{0};
        std::optional<query::CompiledSelectPlan> cached_plan;
    };

    static constexpr std::size_t kAdHocParseCacheCap = 64;
    using ParseCacheList = std::list<std::pair<std::string, std::shared_ptr<query::Statement>>>;
    std::shared_ptr<query::Statement> lookup_parse_cache_locked(std::string_view sql);
    void insert_parse_cache_locked(std::string_view sql, std::shared_ptr<query::Statement> stmt);

    struct CursorEntry {
        std::shared_ptr<query::Statement> stmt;
        query::QueryEngine::BuiltSelectPlan built;
        std::vector<std::string> columns;
        std::optional<Tuple> prefetched_row;
        uint64_t catalog_epoch{0};
        bool bound_to_explicit_txn{false};
        bool exhausted{false};
    };

    void close_txn_cursors_locked();

    Database* db_{nullptr};
    std::shared_ptr<std::atomic<bool>> db_alive_;
    mutable std::mutex session_mutex_;
    transaction::Transaction* active_txn_{nullptr};
    transaction::IsolationLevel isolation_level_{transaction::IsolationLevel::READ_COMMITTED};
    AuthPrincipal principal_{};
    uint64_t next_prepared_id_{1};
    std::unordered_map<uint64_t, PreparedEntry> prepared_stmts_;
    uint64_t next_cursor_id_{1};
    std::unordered_map<uint64_t, CursorEntry> open_cursors_;
    ParseCacheList ad_hoc_parse_lru_;
    std::unordered_map<std::string, ParseCacheList::iterator> ad_hoc_parse_map_;
};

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

    [[nodiscard]] std::unique_ptr<Session> create_session();

    [[nodiscard]] Result<QueryResult> execute(std::string_view sql);
    [[nodiscard]] Result<std::string> explain(std::string_view sql) const;
    [[nodiscard]] Result<void> checkpoint();
    [[nodiscard]] Result<void> backup_to(const std::filesystem::path& dest_path);

    void start_vacuum_worker(
        std::chrono::milliseconds interval = std::chrono::milliseconds(500));
    void stop_vacuum_worker();

    [[nodiscard]] DatabaseStats stats() const;
    [[nodiscard]] std::vector<std::string> list_tables() const;
    [[nodiscard]] std::optional<TableInfo> table_schema(std::string_view table_name) const;
    [[nodiscard]] bool in_transaction() const noexcept;

    [[nodiscard]] Result<void> upsert_user(const Session& actor, std::string_view username,
                                           std::string_view password, UserRole role,
                                           std::vector<std::string> allowed_tables = {});
    [[nodiscard]] Result<void> alter_user(const Session& actor, std::string_view username,
                                          std::string_view current_password,
                                          std::string_view attribute, std::string_view new_value,
                                          std::vector<std::string> new_allowed_tables = {});
    [[nodiscard]] Result<std::vector<UserSummary>> list_users(const Session& actor) const;

    // Internal accessors for advanced diagnostics / crash-recovery testing.
    [[nodiscard]] storage::DiskManager* disk_manager() noexcept { return disk_manager_.get(); }
    [[nodiscard]] storage::BufferPool* buffer_pool() noexcept { return buffer_pool_.get(); }
    [[nodiscard]] transaction::WALManager* wal_manager() noexcept { return wal_manager_.get(); }
    [[nodiscard]] query::Catalog* catalog() noexcept { return catalog_.get(); }
    [[nodiscard]] const query::Catalog* catalog() const noexcept { return catalog_.get(); }
    [[nodiscard]] transaction::TransactionManager* transaction_manager() noexcept
    {
        return txn_manager_.get();
    }

    // Simulates an abrupt process crash by suppressing destructor checkpoint/flush.
    void simulate_crash() noexcept { crashed_ = true; }

private:
    friend class Session;
    Database() = default;

    [[nodiscard]] Result<QueryResult> execute_on_session(Session& session, std::string_view sql);
    [[nodiscard]] Result<QueryResult> execute_statement_on_session(
        Session& session, const query::Statement& stmt, const std::vector<Value>* params);
    [[nodiscard]] Result<QueryResult> exec_fast_point_lookup_on_session(
        Session& session, const query::CompiledSelectPlan& plan, const Value& bound_key);
    [[nodiscard]] Result<OpenCursorInfo> open_cursor_on_session(
        Session& session, std::shared_ptr<query::Statement> stmt,
        const std::vector<Value>* params, uint32_t batch_size);
    [[nodiscard]] Result<CursorBatch> fetch_cursor_on_session(Session& session, uint64_t cursor_id,
                                                              uint32_t batch_size);
    [[nodiscard]] Result<void> close_cursor_on_session(Session& session, uint64_t cursor_id);
    [[nodiscard]] Result<std::string> explain_on_session(const Session& session,
                                                         std::string_view sql) const;
    [[nodiscard]] Result<void> authenticate_session(Session& session, std::string_view username,
                                                    std::string_view password);
    [[nodiscard]] Result<void> ensure_users_table_locked();
    [[nodiscard]] Result<QueryResult> execute_internal_locked(const query::Statement& stmt);
    [[nodiscard]] Result<QueryResult> vacuum_full_locked(Session& session,
                                                         const query::VacuumStmt& stmt);

    std::filesystem::path db_path_;
    Config config_{};

    std::unique_ptr<storage::DiskManager> disk_manager_;
    std::unique_ptr<transaction::WALManager> wal_manager_;
    std::unique_ptr<storage::BufferPool> buffer_pool_;
    std::unique_ptr<transaction::TransactionManager> txn_manager_;
    std::unique_ptr<query::Catalog> catalog_;
    std::unique_ptr<query::StatsCatalog> stats_catalog_;
    std::unique_ptr<query::QueryEngine> query_engine_;

    std::shared_ptr<std::atomic<bool>> alive_{std::make_shared<std::atomic<bool>>(true)};
    Session default_session_{this, alive_};
    RecoveryStats last_recovery_{};
    bool crashed_{false};
    std::atomic<uint64_t> catalog_epoch_{0};
    mutable std::shared_mutex schema_latch_;
};

} // namespace tdb
