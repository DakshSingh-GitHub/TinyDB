#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#include "tinydb/common/config.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/storage/buffer_pool.hpp"
#include "tinydb/storage/disk_manager.hpp"

namespace tinydb::transaction {

inline constexpr SlotID FULL_PAGE_SLOT = INVALID_SLOT_ID;

enum class LogRecordType : uint8_t {
    BEGIN = 1,
    INSERT = 2,
    UPDATE = 3,
    DELETE = 4,
    COMMIT = 5,
    ABORT = 6,
    CLR = 7,
    CHECKPOINT = 8,
    FORWARD = 9,
    PREPARE = 10,
    BTREE_INSERT = 11,
    BTREE_DELETE = 12,
};

enum class ClrAction : uint8_t {
    NONE = 0,
    UNDO_INSERT = 1,
    UNDO_UPDATE = 2,
    UNDO_DELETE = 3,
    UNDO_PAGE_WRITE = 4,
    UNDO_FORWARD = 5,
    UNDO_BTREE_INSERT = 6,
    UNDO_BTREE_DELETE = 7,
};

struct LogRecord {
    LSN lsn{INVALID_LSN};
    LSN prev_lsn{INVALID_LSN};
    TxnID txn_id{INVALID_TXN_ID};
    LogRecordType type{LogRecordType::BEGIN};
    ClrAction clr_action{ClrAction::NONE};
    LSN undo_next_lsn{INVALID_LSN};
    PageID page_id{INVALID_PAGE_ID};
    SlotID slot_id{0};
    std::vector<std::byte> before_image;
    std::vector<std::byte> after_image;
};

class WALManager : public storage::LogFlusher {
public:
    explicit WALManager(storage::DiskManager* disk_manager, bool sync_on_flush = true,
                        uint32_t group_commit_linger_us = 0);
    ~WALManager() override = default;

    WALManager(const WALManager&) = delete;
    WALManager& operator=(const WALManager&) = delete;

    [[nodiscard]] Result<LSN> append_record(LogRecord& record);
    [[nodiscard]] Result<void> flush_to(LSN target_lsn) override;
    [[nodiscard]] Result<void> flush_all();
    [[nodiscard]] Result<std::vector<LogRecord>> read_all_records() const;
    [[nodiscard]] Result<void> truncate();

    [[nodiscard]] LSN next_lsn() const noexcept { return next_lsn_.load(); }
    [[nodiscard]] LSN flushed_lsn() const noexcept { return flushed_lsn_.load(); }
    [[nodiscard]] uint64_t flush_count() const noexcept { return flush_count_.load(); }
    void set_next_lsn(LSN lsn) noexcept;

private:
    [[nodiscard]] Result<void> flush_locked();

    storage::DiskManager* disk_manager_;
    bool sync_on_flush_{true};
    uint32_t group_commit_linger_us_{0};

    mutable std::mutex mutex_;
    mutable std::mutex flush_mutex_;
    std::vector<std::byte> log_buffer_;
    std::vector<std::byte> flush_buffer_;
    LSN buffered_max_lsn_{INVALID_LSN};
    std::atomic<LSN> next_lsn_{1};
    std::atomic<LSN> flushed_lsn_{INVALID_LSN};
    std::atomic<uint64_t> flush_count_{0};
};

} // namespace tinydb::transaction
