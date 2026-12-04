#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "tinydb/common/config.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/storage/buffer_pool.hpp"
#include "tinydb/transaction/wal_manager.hpp"

namespace tinydb::transaction {

enum class TxnState : uint8_t {
    ACTIVE = 0,
    COMMITTED = 1,
    ABORTED = 2,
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
    LSN last_lsn{INVALID_LSN};
    std::vector<UndoEntry> write_set;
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
    TransactionManager(storage::BufferPool* buffer_pool, WALManager* wal_manager);
    ~TransactionManager() = default;

    TransactionManager(const TransactionManager&) = delete;
    TransactionManager& operator=(const TransactionManager&) = delete;

    [[nodiscard]] Result<Transaction*> begin();
    [[nodiscard]] Result<void> commit(Transaction& txn);
    [[nodiscard]] Result<void> abort(Transaction& txn);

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

    [[nodiscard]] Result<void> checkpoint();
    [[nodiscard]] Result<RecoveryStats> recover();

    [[nodiscard]] std::size_t active_txn_count() const noexcept;

private:
    [[nodiscard]] Result<void> apply_undo_mutation(LogRecordType original_type, PageID page_id,
                                                   SlotID slot_id,
                                                   std::span<const std::byte> before_image,
                                                   LSN clr_lsn);
    [[nodiscard]] Result<void> apply_redo_record(const LogRecord& rec);

    storage::BufferPool* buffer_pool_;
    WALManager* wal_manager_;

    mutable std::mutex mutex_;
    std::atomic<TxnID> next_txn_id_{1};
    std::unordered_map<TxnID, std::unique_ptr<Transaction>> active_txns_;
};

} // namespace tinydb::transaction
