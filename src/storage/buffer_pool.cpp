#include "tinydb/storage/buffer_pool.hpp"

#include <cstring>
#include <utility>

#include "tinydb/storage/slotted_page.hpp"

namespace tinydb::storage {

// ---- ReadPageGuard ----

ReadPageGuard::ReadPageGuard(BufferPool* pool, FrameID frame_id, PageID page_id) noexcept
    : pool_(pool), frame_id_(frame_id), page_id_(page_id)
{}

ReadPageGuard::~ReadPageGuard()
{
    drop();
}

ReadPageGuard::ReadPageGuard(ReadPageGuard&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr))
    , frame_id_(other.frame_id_)
    , page_id_(std::exchange(other.page_id_, INVALID_PAGE_ID))
{}

ReadPageGuard& ReadPageGuard::operator=(ReadPageGuard&& other) noexcept
{
    if (this != &other) {
        drop();
        pool_ = std::exchange(other.pool_, nullptr);
        frame_id_ = other.frame_id_;
        page_id_ = std::exchange(other.page_id_, INVALID_PAGE_ID);
    }
    return *this;
}

std::span<const std::byte, PAGE_SIZE> ReadPageGuard::data() const noexcept
{
    return pool_->frames_[frame_id_].data;
}

void ReadPageGuard::drop() noexcept
{
    if (pool_ != nullptr) {
        pool_->release_read(frame_id_);
        pool_ = nullptr;
        page_id_ = INVALID_PAGE_ID;
    }
}

// ---- WritePageGuard ----

WritePageGuard::WritePageGuard(BufferPool* pool, FrameID frame_id, PageID page_id) noexcept
    : pool_(pool), frame_id_(frame_id), page_id_(page_id), dirty_(true)
{}

WritePageGuard::~WritePageGuard()
{
    drop();
}

WritePageGuard::WritePageGuard(WritePageGuard&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr))
    , frame_id_(other.frame_id_)
    , page_id_(std::exchange(other.page_id_, INVALID_PAGE_ID))
    , dirty_(other.dirty_)
{}

WritePageGuard& WritePageGuard::operator=(WritePageGuard&& other) noexcept
{
    if (this != &other) {
        drop();
        pool_ = std::exchange(other.pool_, nullptr);
        frame_id_ = other.frame_id_;
        page_id_ = std::exchange(other.page_id_, INVALID_PAGE_ID);
        dirty_ = other.dirty_;
    }
    return *this;
}

std::span<std::byte, PAGE_SIZE> WritePageGuard::data() noexcept
{
    dirty_ = true;
    return pool_->frames_[frame_id_].data;
}

std::span<const std::byte, PAGE_SIZE> WritePageGuard::const_data() const noexcept
{
    return pool_->frames_[frame_id_].data;
}

void WritePageGuard::drop() noexcept
{
    if (pool_ != nullptr) {
        pool_->release_write(frame_id_, dirty_);
        pool_ = nullptr;
        page_id_ = INVALID_PAGE_ID;
    }
}

// ---- BufferPool ----

BufferPool::BufferPool(DiskManager* disk_manager, std::size_t pool_size, LogFlusher* log_flusher)
    : disk_manager_(disk_manager)
    , log_flusher_(log_flusher)
    , frames_(pool_size == 0 ? 1 : pool_size)
{
    free_list_.reserve(frames_.size());
    for (std::size_t i = frames_.size(); i > 0; --i) {
        free_list_.push_back(static_cast<FrameID>(i - 1));
    }
}

Result<void> BufferPool::flush_frame_locked(Frame& frame)
{
    if (!frame.is_dirty.load(std::memory_order_acquire) || frame.page_id == INVALID_PAGE_ID) {
        return {};
    }

    // Enforce Write-Ahead Logging rule: flush WAL up to page_lsn before writing dirty page.
    const LSN page_lsn = read_page_lsn(frame.data);
    if (log_flusher_ != nullptr && page_lsn != INVALID_LSN) {
        if (auto res = log_flusher_->flush_to(page_lsn); !res) {
            return res;
        }
    }

    if (auto res = disk_manager_->write_page(frame.page_id, frame.data); !res) {
        return res;
    }
    frame.is_dirty.store(false, std::memory_order_release);
    return {};
}

Result<FrameID> BufferPool::acquire_free_or_victim_locked()
{
    if (!free_list_.empty()) {
        const FrameID fid = free_list_.back();
        free_list_.pop_back();
        return fid;
    }

    // Clock (Second-Chance) eviction algorithm.
    const std::size_t n = frames_.size();
    for (std::size_t scanned = 0; scanned < 2 * n; ++scanned) {
        const std::size_t idx = clock_hand_;
        clock_hand_ = (clock_hand_ + 1) % n;

        Frame& candidate = frames_[idx];
        if (candidate.pin_count > 0) {
            continue;
        }
        if (candidate.ref_bit) {
            candidate.ref_bit = false;
            continue;
        }

        if (candidate.is_dirty) {
            if (auto res = flush_frame_locked(candidate); !res) {
                return std::unexpected(res.error());
            }
        }
        if (candidate.page_id != INVALID_PAGE_ID) {
            page_table_.erase(candidate.page_id);
            eviction_count_.fetch_add(1, std::memory_order_relaxed);
        }
        candidate.page_id = INVALID_PAGE_ID;
        candidate.is_dirty = false;
        return static_cast<FrameID>(idx);
    }

    return make_error(ErrorCode::OutOfMemory,
                      "BufferPool full: all frames are currently pinned");
}

Result<FrameID> BufferPool::fetch_frame(PageID page_id)
{
    if (page_id == INVALID_PAGE_ID) {
        return make_error(ErrorCode::InvalidArgument, "Cannot fetch INVALID_PAGE_ID");
    }

    std::lock_guard lock(mutex_);
    if (auto it = page_table_.find(page_id); it != page_table_.end()) {
        const FrameID fid = it->second;
        Frame& frame = frames_[fid];
        ++frame.pin_count;
        frame.ref_bit = true;
        hit_count_.fetch_add(1, std::memory_order_relaxed);
        return fid;
    }

    miss_count_.fetch_add(1, std::memory_order_relaxed);
    auto victim = acquire_free_or_victim_locked();
    if (!victim) {
        return std::unexpected(victim.error());
    }

    const FrameID fid = *victim;
    Frame& frame = frames_[fid];
    if (auto res = disk_manager_->read_page(page_id, frame.data); !res) {
        free_list_.push_back(fid);
        return std::unexpected(res.error());
    }

    frame.page_id = page_id;
    frame.pin_count = 1;
    frame.is_dirty = false;
    frame.ref_bit = true;
    page_table_[page_id] = fid;
    return fid;
}

Result<ReadPageGuard> BufferPool::fetch_page_read(PageID page_id)
{
    auto fid = fetch_frame(page_id);
    if (!fid) {
        return std::unexpected(fid.error());
    }
    frames_[*fid].latch.lock_shared();
    return ReadPageGuard(this, *fid, page_id);
}

Result<WritePageGuard> BufferPool::fetch_page_write(PageID page_id)
{
    auto fid = fetch_frame(page_id);
    if (!fid) {
        return std::unexpected(fid.error());
    }
    frames_[*fid].latch.lock();
    return WritePageGuard(this, *fid, page_id);
}

Result<WritePageGuard> BufferPool::new_page(PageID& out_page_id)
{
    std::unique_lock lock(mutex_);
    auto victim = acquire_free_or_victim_locked();
    if (!victim) {
        return std::unexpected(victim.error());
    }

    auto alloc = disk_manager_->allocate_page();
    if (!alloc) {
        free_list_.push_back(*victim);
        return std::unexpected(alloc.error());
    }

    const FrameID fid = *victim;
    const PageID pid = *alloc;
    Frame& frame = frames_[fid];
    std::memset(frame.data.data(), 0, PAGE_SIZE);
    frame.page_id = pid;
    frame.pin_count = 1;
    frame.is_dirty = true;
    frame.ref_bit = true;
    page_table_[pid] = fid;

    out_page_id = pid;
    lock.unlock();

    frame.latch.lock();
    return WritePageGuard(this, fid, pid);
}

Result<void> BufferPool::flush_page(PageID page_id)
{
    std::lock_guard lock(mutex_);
    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return {};
    }
    Frame& frame = frames_[it->second];
    std::shared_lock page_lock(frame.latch);
    return flush_frame_locked(frame);
}

Result<void> BufferPool::flush_all()
{
    std::lock_guard lock(mutex_);
    for (auto& frame : frames_) {
        if (frame.page_id != INVALID_PAGE_ID && frame.is_dirty) {
            std::shared_lock page_lock(frame.latch);
            if (auto res = flush_frame_locked(frame); !res) {
                return res;
            }
        }
    }
    return disk_manager_->sync();
}

std::size_t BufferPool::pinned_count() const noexcept
{
    std::lock_guard lock(mutex_);
    std::size_t count = 0;
    for (const auto& frame : frames_) {
        if (frame.pin_count > 0) {
            ++count;
        }
    }
    return count;
}

void BufferPool::release_read(FrameID frame_id) noexcept
{
    frames_[frame_id].latch.unlock_shared();
    std::lock_guard lock(mutex_);
    if (frames_[frame_id].pin_count > 0) {
        --frames_[frame_id].pin_count;
    }
}

void BufferPool::release_write(FrameID frame_id, bool mark_dirty) noexcept
{
    if (mark_dirty) {
        frames_[frame_id].is_dirty.store(true, std::memory_order_release);
    }
    frames_[frame_id].latch.unlock();
    std::lock_guard lock(mutex_);
    if (frames_[frame_id].pin_count > 0) {
        --frames_[frame_id].pin_count;
    }
}

} // namespace tinydb::storage
