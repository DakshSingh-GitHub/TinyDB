#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "tinydb/common/config.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/storage/buffer_pool.hpp"
#include "tinydb/transaction/lock_manager.hpp"
#include "tinydb/transaction/mvcc.hpp"
#include "tinydb/transaction/wal_manager.hpp"

namespace tinydb::transaction {

enum class TxnState : uint8_t {
    ACTIVE = 0,
    COMMITTED = 1,
    ABORTED = 2,
    PREPARED = 3,
};

struct Savepoint {
    std::string name;
    std::size_t write_set_size{0};
    LSN last_lsn{INVALID_LSN};
};

struct UndoEntry {
    LogRecordType original_type{LogRecordType::INSERT};
    LSN record_lsn{INVALID_LSN};
    LSN prev_lsn{INVALID_LSN};
    PageID page_id{INVALID_PAGE_ID};
    SlotID slot_id{0};
    std::vector<std::byte> before_image;
};

struct Transaction {
    TxnID txn_id{INVALID_TXN_ID};
    TxnState state{TxnState::ACTIVE};
    IsolationLevel isolation_level{IsolationLevel::READ_COMMITTED};
    Snapshot snapshot{};
    LSN last_lsn{INVALID_LSN};
    std::vector<UndoEntry> write_set;
    std::vector<Savepoint> savepoints;
    std::vector<PageID> pending_free_pages;
    std::string prepared_gid;
    bool touched_catalog{false};
};

struct RecoveryStats {
    uint64_t records_scanned{0};
    uint64_t redone_ops{0};
    uint64_t undone_ops{0};
    uint64_t committed_txns{0};
    uint64_t aborted_txns{0};
};

class TransactionManager {
public:
    using FreePagesCallback = std::function<void(std::span<const PageID>)>;

    TransactionManager(storage::BufferPool* buffer_pool, WALManager* wal_manager);
    ~TransactionManager() = default;

    void set_free_pages_callback(FreePagesCallback cb) { on_free_pages_ = std::move(cb); }

    TransactionManager(const TransactionManager&) = delete;
    TransactionManager& operator=(const TransactionManager&) = delete;

    [[nodiscard]] Result<Transaction*> begin(
        IsolationLevel iso = IsolationLevel::READ_COMMITTED);
    [[nodiscard]] Result<void> commit(Transaction& txn);
    [[nodiscard]] Result<void> abort(Transaction& txn);

    // Nested transactions (Savepoints)
    [[nodiscard]] Result<void> savepoint(Transaction& txn, std::string_view name);
    [[nodiscard]] Result<void> release_savepoint(Transaction& txn, std::string_view name);
    [[nodiscard]] Result<void> rollback_to_savepoint(Transaction& txn, std::string_view name);

    // Two-Phase Commit (2PC)
    [[nodiscard]] Result<void> prepare(Transaction& txn, std::string_view gid);
    [[nodiscard]] Result<void> commit_prepared(std::string_view gid);
    [[nodiscard]] Result<void> rollback_prepared(std::string_view gid);

    // MVCC & Locking accessors
    [[nodiscard]] Snapshot refresh_snapshot(Transaction& txn);
    [[nodiscard]] Snapshot current_snapshot() const;
    [[nodiscard]] TxnID next_txn_id() const noexcept
    {
        return next_txn_id_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool has_pending_transactions() const;
    [[nodiscard]] LockManager& lock_manager() noexcept { return lock_manager_; }
    [[nodiscard]] const LockManager& lock_manager() const noexcept { return lock_manager_; }
    [[nodiscard]] MvccManager& mvcc_manager() noexcept { return mvcc_manager_; }
    [[nodiscard]] const MvccManager& mvcc_manager() const noexcept { return mvcc_manager_; }

    [[nodiscard]] Result<LSN> log_insert(Transaction& txn, PageID page_id, SlotID slot_id,
                                         std::span<const std::byte> after_image);
    [[nodiscard]] Result<LSN> log_update(Transaction& txn, PageID page_id, SlotID slot_id,
                                         std::span<const std::byte> before_image,
                                         std::span<const std::byte> after_image);
    [[nodiscard]] Result<LSN> log_delete(Transaction& txn, PageID page_id, SlotID slot_id,
                                         std::span<const std::byte> before_image);
    [[nodiscard]] Result<LSN> log_forward(Transaction& txn, PageID page_id, SlotID slot_id,
                                          std::span<const std::byte> before_image,
                                          RID target_rid);
    [[nodiscard]] Result<LSN> log_page_write(Transaction& txn, PageID page_id,
                                             std::span<const std::byte, PAGE_SIZE> before_image,
                                             std::span<const std::byte, PAGE_SIZE> after_image);
    [[nodiscard]] Result<LSN> log_btree_insert(Transaction& txn, PageID page_id,
                                               std::span<const std::byte> entry_bytes);
    [[nodiscard]] Result<LSN> log_btree_delete(Transaction& txn, PageID page_id,
                                               std::span<const std::byte> entry_bytes);

    [[nodiscard]] Result<void> checkpoint();
    [[nodiscard]] Result<RecoveryStats> recover();

    [[nodiscard]] std::size_t active_txn_count() const noexcept;

private:
    [[nodiscard]] Result<void> apply_undo_mutation(LogRecordType original_type, PageID page_id,
                                                   SlotID slot_id,
                                                   std::span<const std::byte> before_image,
                                                   LSN clr_lsn);
    [[nodiscard]] Result<void> apply_redo_record(const LogRecord& rec);

    [[nodiscard]] Result<void> undo_write_set_range(Transaction& txn, std::size_t target_size);

    storage::BufferPool* buffer_pool_;
    WALManager* wal_manager_;
    LockManager lock_manager_;
    MvccManager mvcc_manager_;
    FreePagesCallback on_free_pages_;

    mutable std::mutex mutex_;
    std::atomic<TxnID> next_txn_id_{1};
    std::unordered_map<TxnID, std::unique_ptr<Transaction>> active_txns_;
    std::unordered_map<std::string, std::unique_ptr<Transaction>> prepared_txns_;
};

} // namespace tinydb::transaction
