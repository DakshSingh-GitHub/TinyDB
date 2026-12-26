#include "tinydb/storage/buffer_pool.hpp"

#include <algorithm>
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

BufferPool::BufferPool(DiskManager* disk_manager, std::size_t pool_size, LogFlusher* log_flusher,
                       ReplacementPolicy policy)
    : disk_manager_(disk_manager)
    , log_flusher_(log_flusher)
    , policy_(policy)
    , frames_(pool_size == 0 ? 1 : pool_size)
    , arc_replacer_(pool_size == 0 ? 1 : pool_size)
{
    free_list_.reserve(frames_.size());
    for (std::size_t i = frames_.size(); i > 0; --i) {
        free_list_.push_back(static_cast<FrameID>(i - 1));
    }
}

Result<void> BufferPool::flush_frame_unlocked(Frame& frame)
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

    if (frame.page_id != CATALOG_PAGE_ID) {
        update_heap_page_checksum(frame.data);
    }

    if (auto res = disk_manager_->write_page(frame.page_id, frame.data); !res) {
        return res;
    }
    frame.is_dirty.store(false, std::memory_order_release);
    return {};
}

std::optional<FrameID> BufferPool::select_clock_victim_locked()
{
    const std::size_t n = frames_.size();
    for (std::size_t scanned = 0; scanned < 2 * n; ++scanned) {
        const std::size_t idx = clock_hand_;
        clock_hand_ = (clock_hand_ + 1) % n;

        Frame& candidate = frames_[idx];
        if (candidate.state != FrameState::READY ||
            candidate.pin_count.load(std::memory_order_acquire) > 0) {
            continue;
        }
        if (candidate.ref_bit) {
            candidate.ref_bit = false;
            continue;
        }
        return static_cast<FrameID>(idx);
    }
    return std::nullopt;
}

Result<FrameID> BufferPool::acquire_free_or_evict(std::unique_lock<std::mutex>& lock)
{
    if (!free_list_.empty()) {
        const FrameID fid = free_list_.back();
        free_list_.pop_back();
        return fid;
    }

    std::optional<FrameID> victim_fid;
    if (policy_ == ReplacementPolicy::ARC) {
        if (auto evicted = arc_replacer_.evict()) {
            victim_fid = evicted->first;
        }
    } else {
        victim_fid = select_clock_victim_locked();
    }

    if (!victim_fid) {
        return make_error(ErrorCode::OutOfMemory,
                          "BufferPool full: all frames are currently pinned");
    }

    const FrameID fid = *victim_fid;
    Frame& candidate = frames_[fid];
    const PageID old_pid = candidate.page_id;

    if (candidate.is_dirty.load(std::memory_order_acquire) && old_pid != INVALID_PAGE_ID) {
        // Keep old_pid in page_table_ with EVICTING state so concurrent fetchers wait
        // until the dirty write completes before reading old_pid from disk.
        candidate.state = FrameState::EVICTING;
        candidate.pin_count.store(1, std::memory_order_release);
        if (policy_ == ReplacementPolicy::ARC) {
            arc_replacer_.set_evictable(fid, false);
        }

        lock.unlock();
        auto flush_res = flush_frame_unlocked(candidate);
        lock.lock();

        if (!flush_res) {
            // Preserve the dirty page in page_table_ so unflushed changes are not lost.
            candidate.state = FrameState::READY;
            candidate.pin_count.store(0, std::memory_order_release);
            if (policy_ == ReplacementPolicy::ARC) {
                arc_replacer_.set_evictable(fid, true);
            }
            io_cv_.notify_all();
            return std::unexpected(flush_res.error());
        }
        page_table_.erase(old_pid);
        eviction_count_.fetch_add(1, std::memory_order_relaxed);
    } else if (old_pid != INVALID_PAGE_ID) {
        page_table_.erase(old_pid);
        eviction_count_.fetch_add(1, std::memory_order_relaxed);
    }

    candidate.page_id = INVALID_PAGE_ID;
    candidate.is_dirty.store(false, std::memory_order_release);
    candidate.state = FrameState::FREE;
    candidate.pin_count.store(0, std::memory_order_release);
    return fid;
}

Result<FrameID> BufferPool::fetch_frame(PageID page_id)
{
    if (page_id == INVALID_PAGE_ID) {
        return make_error(ErrorCode::InvalidArgument, "Cannot fetch INVALID_PAGE_ID");
    }

    std::unique_lock lock(mutex_);
    while (true) {
        if (auto it = page_table_.find(page_id); it != page_table_.end()) {
            const FrameID fid = it->second;
            Frame& frame = frames_[fid];

            if (frame.state == FrameState::EVICTING) {
                io_cv_.wait(lock, [&] { return frame.state != FrameState::EVICTING; });
                continue;
            }

            frame.pin_count.fetch_add(1, std::memory_order_acq_rel);
            frame.ref_bit = true;
            if (policy_ == ReplacementPolicy::ARC) {
                arc_replacer_.set_evictable(fid, false);
            }

            if (frame.state == FrameState::LOADING) {
                io_cv_.wait(lock, [&] { return frame.state != FrameState::LOADING; });
                if (frame.io_failed || frame.page_id != page_id) {
                    if (frame.pin_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        if (frame.state == FrameState::FREE) {
                            frame.page_id = INVALID_PAGE_ID;
                            free_list_.push_back(fid);
                        } else if (policy_ == ReplacementPolicy::ARC) {
                            arc_replacer_.set_evictable(fid, true);
                        }
                    }
                    return make_error(ErrorCode::IOError, "Concurrent page load failed");
                }
            }

            if (policy_ == ReplacementPolicy::ARC) {
                arc_replacer_.record_access(fid, page_id);
                arc_replacer_.set_evictable(fid, false);
            }
            hit_count_.fetch_add(1, std::memory_order_relaxed);
            return fid;
        }

        miss_count_.fetch_add(1, std::memory_order_relaxed);
        auto victim = acquire_free_or_evict(lock);
        if (!victim) {
            return std::unexpected(victim.error());
        }

        // Re-check if another thread raced to load page_id while we flushed a dirty victim.
        if (page_table_.find(page_id) != page_table_.end()) {
            free_list_.push_back(*victim);
            continue;
        }

        const FrameID fid = *victim;
        Frame& frame = frames_[fid];
        frame.page_id = page_id;
        frame.pin_count.store(1, std::memory_order_release);
        frame.is_dirty.store(false, std::memory_order_release);
        frame.ref_bit = true;
        frame.io_failed = false;
        frame.state = FrameState::LOADING;
        page_table_[page_id] = fid;

        lock.unlock();
        auto read_res = disk_manager_->read_page(page_id, frame.data);
        if (read_res && page_id != CATALOG_PAGE_ID && !verify_heap_page_checksum(frame.data)) {
            read_res = make_error(ErrorCode::CorruptPage,
                                  "Heap page checksum mismatch on page " + std::to_string(page_id));
        }
        lock.lock();

        if (!read_res) {
            frame.io_failed = true;
            frame.state = FrameState::FREE;
            page_table_.erase(page_id);
            if (frame.pin_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                frame.page_id = INVALID_PAGE_ID;
                free_list_.push_back(fid);
            }
            io_cv_.notify_all();
            return std::unexpected(read_res.error());
        }

        frame.state = FrameState::READY;
        if (policy_ == ReplacementPolicy::ARC) {
            arc_replacer_.record_access(fid, page_id);
            arc_replacer_.set_evictable(fid, false);
        }
        io_cv_.notify_all();
        return fid;
    }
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

Result<std::optional<ReadPageGuard>> BufferPool::try_fetch_page_read(PageID page_id)
{
    auto fid = fetch_frame(page_id);
    if (!fid) {
        return std::unexpected(fid.error());
    }
    if (!frames_[*fid].latch.try_lock_shared()) {
        std::lock_guard lock(mutex_);
        unpin_frame_locked(*fid);
        return std::optional<ReadPageGuard>{std::nullopt};
    }
    return std::optional<ReadPageGuard>{ReadPageGuard(this, *fid, page_id)};
}

Result<std::optional<WritePageGuard>> BufferPool::try_fetch_page_write(PageID page_id)
{
    auto fid = fetch_frame(page_id);
    if (!fid) {
        return std::unexpected(fid.error());
    }
    if (!frames_[*fid].latch.try_lock()) {
        std::lock_guard lock(mutex_);
        unpin_frame_locked(*fid);
        return std::optional<WritePageGuard>{std::nullopt};
    }
    return std::optional<WritePageGuard>{WritePageGuard(this, *fid, page_id)};
}

Result<WritePageGuard> BufferPool::new_page(PageID& out_page_id)
{
    std::unique_lock lock(mutex_);
    auto victim = acquire_free_or_evict(lock);
    if (!victim) {
        return std::unexpected(victim.error());
    }

    PageID pid = INVALID_PAGE_ID;
    while (!reusable_pages_.empty()) {
        const PageID cand = reusable_pages_.back();
        reusable_pages_.pop_back();
        if (cand == CATALOG_PAGE_ID || cand == INVALID_PAGE_ID) {
            continue;
        }
        if (page_table_.find(cand) != page_table_.end()) {
            continue;
        }
        pid = cand;
        break;
    }

    if (pid == INVALID_PAGE_ID) {
        auto alloc = disk_manager_->allocate_page();
        if (!alloc) {
            free_list_.push_back(*victim);
            return std::unexpected(alloc.error());
        }
        pid = *alloc;
    }

    const FrameID fid = *victim;
    Frame& frame = frames_[fid];
    std::memset(frame.data.data(), 0, PAGE_SIZE);
    frame.page_id = pid;
    frame.pin_count.store(1, std::memory_order_release);
    frame.is_dirty.store(true, std::memory_order_release);
    frame.ref_bit = true;
    frame.io_failed = false;
    // Acquire frame.latch before publishing READY in page_table_ so no concurrent
    // reader can observe an uninitialized zeroed page before the caller populates it.
    frame.latch.lock();
    frame.state = FrameState::READY;
    page_table_[pid] = fid;

    if (policy_ == ReplacementPolicy::ARC) {
        arc_replacer_.record_access(fid, pid);
        arc_replacer_.set_evictable(fid, false);
    }

    out_page_id = pid;
    io_cv_.notify_all();
    lock.unlock();

    return WritePageGuard(this, fid, pid);
}

Result<void> BufferPool::flush_page(PageID page_id)
{
    FrameID fid = 0;
    {
        std::unique_lock lock(mutex_);
        while (true) {
            auto it = page_table_.find(page_id);
            if (it == page_table_.end()) {
                return {};
            }
            fid = it->second;
            Frame& frame = frames_[fid];
            if (frame.state == FrameState::LOADING || frame.state == FrameState::EVICTING) {
                io_cv_.wait(lock, [&] {
                    return frame.state != FrameState::LOADING &&
                           frame.state != FrameState::EVICTING;
                });
                continue;
            }
            break;
        }
        frames_[fid].pin_count.fetch_add(1, std::memory_order_acq_rel);
        if (policy_ == ReplacementPolicy::ARC) {
            arc_replacer_.set_evictable(fid, false);
        }
    }

    Result<void> res{};
    {
        std::shared_lock page_lock(frames_[fid].latch);
        res = flush_frame_unlocked(frames_[fid]);
    }

    {
        std::lock_guard lock(mutex_);
        unpin_frame_locked(fid);
    }
    return res;
}

Result<void> BufferPool::flush_all()
{
    std::vector<PageID> dirty_pages;
    {
        std::lock_guard lock(mutex_);
        dirty_pages.reserve(frames_.size());
        for (const auto& frame : frames_) {
            if (frame.page_id != INVALID_PAGE_ID &&
                frame.is_dirty.load(std::memory_order_acquire)) {
                dirty_pages.push_back(frame.page_id);
            }
        }
    }

    for (PageID pid : dirty_pages) {
        if (auto res = flush_page(pid); !res) {
            return res;
        }
    }
    return disk_manager_->sync();
}

std::size_t BufferPool::pinned_count() const noexcept
{
    std::lock_guard lock(mutex_);
    std::size_t count = 0;
    for (const auto& frame : frames_) {
        if (frame.pin_count.load(std::memory_order_acquire) > 0) {
            ++count;
        }
    }
    return count;
}

uint32_t BufferPool::pin_count(PageID page_id) const noexcept
{
    std::lock_guard lock(mutex_);
    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return 0;
    }
    return frames_[it->second].pin_count.load(std::memory_order_acquire);
}

void BufferPool::reclaim_pages(std::span<const PageID> pages)
{
    std::lock_guard lock(mutex_);
    for (PageID pid : pages) {
        if (pid == CATALOG_PAGE_ID || pid == INVALID_PAGE_ID) {
            continue;
        }
        if (auto it = page_table_.find(pid); it != page_table_.end()) {
            const FrameID fid = it->second;
            Frame& frame = frames_[fid];
            if (frame.state == FrameState::READY &&
                frame.pin_count.load(std::memory_order_acquire) == 0) {
                page_table_.erase(it);
                if (policy_ == ReplacementPolicy::ARC) {
                    arc_replacer_.remove(fid);
                }
                frame.page_id = INVALID_PAGE_ID;
                frame.is_dirty.store(false, std::memory_order_release);
                frame.state = FrameState::FREE;
                free_list_.push_back(fid);
            } else {
                // Skip pages still pinned/in-flight; they won't be reused prematurely.
                continue;
            }
        }
        if (std::find(reusable_pages_.begin(), reusable_pages_.end(), pid) ==
            reusable_pages_.end()) {
            reusable_pages_.push_back(pid);
        }
    }
}

std::vector<PageID> BufferPool::snapshot_reusable_pages() const
{
    std::lock_guard lock(mutex_);
    return reusable_pages_;
}

void BufferPool::set_reusable_pages(std::vector<PageID> pages)
{
    std::lock_guard lock(mutex_);
    reusable_pages_ = std::move(pages);
}

std::size_t BufferPool::reusable_page_count() const noexcept
{
    std::lock_guard lock(mutex_);
    return reusable_pages_.size();
}

void BufferPool::unpin_frame_locked(FrameID frame_id) noexcept
{
    Frame& frame = frames_[frame_id];
    const uint32_t prev = frame.pin_count.fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 1 && frame.state == FrameState::READY && policy_ == ReplacementPolicy::ARC) {
        arc_replacer_.set_evictable(frame_id, true);
    }
}

void BufferPool::release_read(FrameID frame_id) noexcept
{
    frames_[frame_id].latch.unlock_shared();
    std::lock_guard lock(mutex_);
    unpin_frame_locked(frame_id);
}

void BufferPool::release_write(FrameID frame_id, bool mark_dirty) noexcept
{
    if (mark_dirty) {
        frames_[frame_id].is_dirty.store(true, std::memory_order_release);
    }
    frames_[frame_id].latch.unlock();
    std::lock_guard lock(mutex_);
    unpin_frame_locked(frame_id);
}

} // namespace tinydb::storage
