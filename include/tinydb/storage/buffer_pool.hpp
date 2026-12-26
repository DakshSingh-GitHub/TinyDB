#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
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

// Fixed-capacity open-addressing hash table with backward-shift deletion.
// Zero heap allocations after construction.
class FlatPageTable {
public:
    explicit FlatPageTable(std::size_t expected_entries = 16);

    [[nodiscard]] std::optional<FrameID> find(PageID key) const noexcept;
    void insert(PageID key, FrameID value) noexcept;
    bool erase(PageID key) noexcept;
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

private:
    struct Entry {
        PageID key{INVALID_PAGE_ID};
        FrameID value{0};
        uint8_t occupied{0};
    };

    [[nodiscard]] std::size_t hash_index(PageID key) const noexcept
    {
        return static_cast<std::size_t>(((key * 0x9E3779B1U) >> 16U) ^ key) & mask_;
    }

    std::vector<Entry> entries_;
    std::size_t mask_{0};
    std::size_t size_{0};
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
    ReadPageGuard(BufferPool* pool, uint32_t shard_idx, FrameID frame_id, PageID page_id) noexcept;

    BufferPool* pool_{nullptr};
    uint32_t shard_idx_{0};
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
    WritePageGuard(BufferPool* pool, uint32_t shard_idx, FrameID frame_id, PageID page_id) noexcept;

    BufferPool* pool_{nullptr};
    uint32_t shard_idx_{0};
    FrameID frame_id_{0};
    PageID page_id_{INVALID_PAGE_ID};
    bool dirty_{true};
};

class BufferPool {
public:
    static constexpr std::size_t kMaxShards = 16;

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

    [[nodiscard]] std::size_t pool_size() const noexcept { return total_frames_; }
    [[nodiscard]] std::size_t shard_count() const noexcept { return shards_.size(); }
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
        std::atomic<PageID> atomic_page_id{INVALID_PAGE_ID};
        std::atomic<uint8_t> atomic_state{0};
        std::atomic<uint32_t> pin_count{0};
        std::atomic<bool> is_dirty{false};
        bool ref_bit{false};
        FrameState state{FrameState::FREE};
        bool io_failed{false};
        std::shared_mutex latch;
    };

    struct alignas(64) Shard {
        Shard(std::size_t num_frames)
            : frames(num_frames), page_table(num_frames), arc_replacer(num_frames)
        {
            free_list.reserve(num_frames);
            for (std::size_t i = num_frames; i > 0; --i) {
                free_list.push_back(static_cast<FrameID>(i - 1));
            }
        }

        mutable std::mutex mutex;
        std::condition_variable io_cv;
        std::vector<Frame> frames;
        FlatPageTable page_table;
        std::vector<FrameID> free_list;
        ARCReplacer arc_replacer;
        std::size_t clock_hand{0};
    };

    [[nodiscard]] uint32_t shard_index(PageID page_id) const noexcept
    {
        return static_cast<uint32_t>(
            (((page_id * 0x9E3779B1U) >> 16U) ^ page_id) & shard_mask_);
    }

    [[nodiscard]] Result<FrameID> fetch_frame(Shard& shard, PageID page_id);
    [[nodiscard]] Result<FrameID> acquire_free_or_evict(Shard& shard,
                                                        std::unique_lock<std::mutex>& lock);
    [[nodiscard]] std::optional<FrameID> select_clock_victim_locked(Shard& shard);
    [[nodiscard]] Result<void> flush_frame_unlocked(Frame& frame);
    void unpin_frame_locked(Shard& shard, FrameID frame_id) noexcept;

    void release_read(uint32_t shard_idx, FrameID frame_id) noexcept;
    void release_write(uint32_t shard_idx, FrameID frame_id, bool mark_dirty) noexcept;

    DiskManager* disk_manager_;
    LogFlusher* log_flusher_{nullptr};
    ReplacementPolicy policy_{ReplacementPolicy::ARC};
    uint64_t pool_id_{0};
    std::size_t total_frames_{0};
    std::size_t shard_mask_{0};

    std::vector<std::unique_ptr<Shard>> shards_;

    mutable std::mutex reusable_mutex_;
    std::vector<PageID> reusable_pages_;

    std::atomic<uint64_t> hit_count_{0};
    std::atomic<uint64_t> miss_count_{0};
    std::atomic<uint64_t> eviction_count_{0};
};

} // namespace tinydb::storage
