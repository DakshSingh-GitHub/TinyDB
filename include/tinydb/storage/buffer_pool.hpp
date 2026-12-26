#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "tinydb/common/config.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/storage/arc_replacer.hpp"
#include "tinydb/storage/disk_manager.hpp"

namespace tinydb::storage {

// Interface used by BufferPool to enforce the Write-Ahead Logging (WAL) rule
// before flushing or evicting any dirty page.
class LogFlusher {
public:
    virtual ~LogFlusher() = default;
    [[nodiscard]] virtual Result<void> flush_to(LSN target_lsn) = 0;
};

enum class ReplacementPolicy : uint8_t {
    ARC = 0,
    CLOCK = 1,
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
               LogFlusher* log_flusher = nullptr,
               ReplacementPolicy policy = ReplacementPolicy::ARC);
    ~BufferPool() = default;

    BufferPool(const BufferPool&) = delete;
    BufferPool& operator=(const BufferPool&) = delete;

    void set_log_flusher(LogFlusher* log_flusher) noexcept { log_flusher_ = log_flusher; }

    [[nodiscard]] Result<ReadPageGuard> fetch_page_read(PageID page_id);
    [[nodiscard]] Result<WritePageGuard> fetch_page_write(PageID page_id);
    [[nodiscard]] Result<std::optional<ReadPageGuard>> try_fetch_page_read(PageID page_id);
    [[nodiscard]] Result<std::optional<WritePageGuard>> try_fetch_page_write(PageID page_id);
    [[nodiscard]] Result<WritePageGuard> new_page(PageID& out_page_id);

    [[nodiscard]] Result<void> flush_page(PageID page_id);
    [[nodiscard]] Result<void> flush_all();

    void reclaim_pages(std::span<const PageID> pages);
    [[nodiscard]] std::vector<PageID> snapshot_reusable_pages() const;
    void set_reusable_pages(std::vector<PageID> pages);
    [[nodiscard]] std::size_t reusable_page_count() const noexcept;

    [[nodiscard]] std::size_t pool_size() const noexcept { return frames_.size(); }
    [[nodiscard]] std::size_t pinned_count() const noexcept;
    [[nodiscard]] uint32_t pin_count(PageID page_id) const noexcept;
    [[nodiscard]] ReplacementPolicy replacement_policy() const noexcept { return policy_; }
    [[nodiscard]] uint64_t hit_count() const noexcept { return hit_count_.load(); }
    [[nodiscard]] uint64_t miss_count() const noexcept { return miss_count_.load(); }
    [[nodiscard]] uint64_t eviction_count() const noexcept { return eviction_count_.load(); }
    [[nodiscard]] DiskManager* disk_manager() const noexcept { return disk_manager_; }

private:
    friend class ReadPageGuard;
    friend class WritePageGuard;

    enum class FrameState : uint8_t {
        FREE = 0,
        LOADING = 1,
        READY = 2,
        EVICTING = 3,
    };

    struct Frame {
        alignas(64) std::array<std::byte, PAGE_SIZE> data{};
        PageID page_id{INVALID_PAGE_ID};
        std::atomic<uint32_t> pin_count{0};
        std::atomic<bool> is_dirty{false};
        bool ref_bit{false};
        FrameState state{FrameState::FREE};
        bool io_failed{false};
        std::shared_mutex latch;
    };

    [[nodiscard]] Result<FrameID> fetch_frame(PageID page_id);
    [[nodiscard]] Result<FrameID> acquire_free_or_evict(std::unique_lock<std::mutex>& lock);
    [[nodiscard]] std::optional<FrameID> select_clock_victim_locked();
    [[nodiscard]] Result<void> flush_frame_unlocked(Frame& frame);
    void unpin_frame_locked(FrameID frame_id) noexcept;

    void release_read(FrameID frame_id) noexcept;
    void release_write(FrameID frame_id, bool mark_dirty) noexcept;

    DiskManager* disk_manager_;
    LogFlusher* log_flusher_{nullptr};
    ReplacementPolicy policy_{ReplacementPolicy::ARC};

    std::vector<Frame> frames_;
    std::unordered_map<PageID, FrameID> page_table_;
    std::vector<FrameID> free_list_;
    std::vector<PageID> reusable_pages_;
    std::size_t clock_hand_{0};
    ARCReplacer arc_replacer_;

    mutable std::mutex mutex_;
    std::condition_variable io_cv_;
    std::atomic<uint64_t> hit_count_{0};
    std::atomic<uint64_t> miss_count_{0};
    std::atomic<uint64_t> eviction_count_{0};
};

} // namespace tinydb::storage
