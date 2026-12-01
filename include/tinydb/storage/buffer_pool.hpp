#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "tinydb/common/config.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/storage/disk_manager.hpp"

namespace tinydb::storage {

// Interface used by BufferPool to enforce the Write-Ahead Logging (WAL) rule
// before flushing or evicting any dirty page.
class LogFlusher {
public:
    virtual ~LogFlusher() = default;
    [[nodiscard]] virtual Result<void> flush_to(LSN target_lsn) = 0;
};

class BufferPool;

class ReadPageGuard {
public:
    ReadPageGuard() = default;
    ~ReadPageGuard();

    ReadPageGuard(const ReadPageGuard&) = delete;
    ReadPageGuard& operator=(const ReadPageGuard&) = delete;

    ReadPageGuard(ReadPageGuard&& other) noexcept;
    ReadPageGuard& operator=(ReadPageGuard&& other) noexcept;

    [[nodiscard]] bool valid() const noexcept { return pool_ != nullptr; }
    [[nodiscard]] PageID page_id() const noexcept { return page_id_; }
    [[nodiscard]] std::span<const std::byte, PAGE_SIZE> data() const noexcept;

    void drop() noexcept;

private:
    friend class BufferPool;
    ReadPageGuard(BufferPool* pool, FrameID frame_id, PageID page_id) noexcept;

    BufferPool* pool_{nullptr};
    FrameID frame_id_{0};
    PageID page_id_{INVALID_PAGE_ID};
};

class WritePageGuard {
public:
    WritePageGuard() = default;
    ~WritePageGuard();

    WritePageGuard(const WritePageGuard&) = delete;
    WritePageGuard& operator=(const WritePageGuard&) = delete;

    WritePageGuard(WritePageGuard&& other) noexcept;
    WritePageGuard& operator=(WritePageGuard&& other) noexcept;

    [[nodiscard]] bool valid() const noexcept { return pool_ != nullptr; }
    [[nodiscard]] PageID page_id() const noexcept { return page_id_; }
    [[nodiscard]] std::span<std::byte, PAGE_SIZE> data() noexcept;
    [[nodiscard]] std::span<const std::byte, PAGE_SIZE> const_data() const noexcept;

    void mark_dirty() noexcept { dirty_ = true; }
    void drop() noexcept;

private:
    friend class BufferPool;
    WritePageGuard(BufferPool* pool, FrameID frame_id, PageID page_id) noexcept;

    BufferPool* pool_{nullptr};
    FrameID frame_id_{0};
    PageID page_id_{INVALID_PAGE_ID};
    bool dirty_{true};
};

class BufferPool {
public:
    BufferPool(DiskManager* disk_manager, std::size_t pool_size = DEFAULT_BUFFER_POOL_SIZE,
               LogFlusher* log_flusher = nullptr);
    ~BufferPool() = default;

    BufferPool(const BufferPool&) = delete;
    BufferPool& operator=(const BufferPool&) = delete;

    void set_log_flusher(LogFlusher* log_flusher) noexcept { log_flusher_ = log_flusher; }

    [[nodiscard]] Result<ReadPageGuard> fetch_page_read(PageID page_id);
    [[nodiscard]] Result<WritePageGuard> fetch_page_write(PageID page_id);
    [[nodiscard]] Result<WritePageGuard> new_page(PageID& out_page_id);

    [[nodiscard]] Result<void> flush_page(PageID page_id);
    [[nodiscard]] Result<void> flush_all();

    [[nodiscard]] std::size_t pool_size() const noexcept { return frames_.size(); }
    [[nodiscard]] std::size_t pinned_count() const noexcept;
    [[nodiscard]] uint64_t hit_count() const noexcept { return hit_count_.load(); }
    [[nodiscard]] uint64_t miss_count() const noexcept { return miss_count_.load(); }
    [[nodiscard]] uint64_t eviction_count() const noexcept { return eviction_count_.load(); }
    [[nodiscard]] DiskManager* disk_manager() const noexcept { return disk_manager_; }

private:
    friend class ReadPageGuard;
    friend class WritePageGuard;

    struct Frame {
        alignas(64) std::array<std::byte, PAGE_SIZE> data{};
        PageID page_id{INVALID_PAGE_ID};
        uint32_t pin_count{0};
        std::atomic<bool> is_dirty{false};
        bool ref_bit{false};
        std::shared_mutex latch;
    };

    [[nodiscard]] Result<FrameID> fetch_frame(PageID page_id);
    [[nodiscard]] Result<FrameID> acquire_free_or_victim_locked();
    [[nodiscard]] Result<void> flush_frame_locked(Frame& frame);

    void release_read(FrameID frame_id) noexcept;
    void release_write(FrameID frame_id, bool mark_dirty) noexcept;

    DiskManager* disk_manager_;
    LogFlusher* log_flusher_{nullptr};

    std::vector<Frame> frames_;
    std::unordered_map<PageID, FrameID> page_table_;
    std::vector<FrameID> free_list_;
    std::size_t clock_hand_{0};

    mutable std::mutex mutex_;
    std::atomic<uint64_t> hit_count_{0};
    std::atomic<uint64_t> miss_count_{0};
    std::atomic<uint64_t> eviction_count_{0};
};

} // namespace tinydb::storage
