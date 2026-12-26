#include "tinydb/storage/buffer_pool.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

#include "tinydb/storage/slotted_page.hpp"

namespace tinydb::storage {

namespace {

std::atomic<uint64_t> g_next_pool_id{1};

constexpr std::size_t kTlsCacheSize = 8;
struct TlsCacheSlot {
    const BufferPool* pool{nullptr};
    uint64_t pool_id{0};
    PageID page_id{INVALID_PAGE_ID};
    uint32_t shard_idx{0};
    FrameID frame_id{0};
};

thread_local std::array<TlsCacheSlot, kTlsCacheSize> t_hot_cache{};

std::size_t next_pow2(std::size_t v) noexcept
{
    std::size_t p = 1;
    while (p < v) {
        p <<= 1U;
    }
    return p;
}

std::size_t compute_num_shards(std::size_t total_frames) noexcept
{
    std::size_t s = BufferPool::kMaxShards;
    while (s > 1 && (total_frames / s) < 8) {
        s >>= 1U;
    }
    return s;
}

} // namespace

// ---- FlatPageTable ----

FlatPageTable::FlatPageTable(std::size_t expected_entries)
{
    const std::size_t cap = next_pow2(std::max<std::size_t>(16, expected_entries * 2));
    entries_.resize(cap);
    mask_ = cap - 1;
}

std::optional<FrameID> FlatPageTable::find(PageID key) const noexcept
{
    std::size_t idx = hash_index(key);
    while (true) {
        const Entry& e = entries_[idx];
        if (!e.occupied) {
            return std::nullopt;
        }
        if (e.key == key) {
            return e.value;
        }
        idx = (idx + 1) & mask_;
    }
}

void FlatPageTable::insert(PageID key, FrameID value) noexcept
{
    std::size_t idx = hash_index(key);
    while (true) {
        Entry& e = entries_[idx];
        if (!e.occupied) {
            e.key = key;
            e.value = value;
            e.occupied = 1;
            ++size_;
            return;
        }
        if (e.key == key) {
            e.value = value;
            return;
        }
        idx = (idx + 1) & mask_;
    }
}

bool FlatPageTable::erase(PageID key) noexcept
{
    std::size_t idx = hash_index(key);
    while (true) {
        if (!entries_[idx].occupied) {
            return false;
        }
        if (entries_[idx].key == key) {
            break;
        }
        idx = (idx + 1) & mask_;
    }

    // Backward-shift deletion keeps probe chains contiguous with zero tombstones.
    std::size_t hole = idx;
    std::size_t cur = (hole + 1) & mask_;
    while (entries_[cur].occupied) {
        const std::size_t ideal = hash_index(entries_[cur].key);
        const bool should_move =
            (cur > hole) ? (ideal <= hole || ideal > cur) : (ideal <= hole && ideal > cur);
        if (should_move) {
            entries_[hole] = entries_[cur];
            hole = cur;
        }
        cur = (cur + 1) & mask_;
    }
    entries_[hole] = Entry{};
    --size_;
    return true;
}

// ---- ReadPageGuard ----

ReadPageGuard::ReadPageGuard(BufferPool* pool, uint32_t shard_idx, FrameID frame_id,
                             PageID page_id) noexcept
    : pool_(pool), shard_idx_(shard_idx), frame_id_(frame_id), page_id_(page_id)
{}

ReadPageGuard::~ReadPageGuard()
{
    drop();
}

ReadPageGuard::ReadPageGuard(ReadPageGuard&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr))
    , shard_idx_(other.shard_idx_)
    , frame_id_(other.frame_id_)
    , page_id_(std::exchange(other.page_id_, INVALID_PAGE_ID))
{}

ReadPageGuard& ReadPageGuard::operator=(ReadPageGuard&& other) noexcept
{
    if (this != &other) {
        drop();
        pool_ = std::exchange(other.pool_, nullptr);
        shard_idx_ = other.shard_idx_;
        frame_id_ = other.frame_id_;
        page_id_ = std::exchange(other.page_id_, INVALID_PAGE_ID);
    }
    return *this;
}

std::span<const std::byte, PAGE_SIZE> ReadPageGuard::data() const noexcept
{
    return pool_->shards_[shard_idx_]->frames[frame_id_].data;
}

void ReadPageGuard::drop() noexcept
{
    if (pool_ != nullptr) {
        pool_->release_read(shard_idx_, frame_id_);
        pool_ = nullptr;
        page_id_ = INVALID_PAGE_ID;
    }
}

// ---- WritePageGuard ----

WritePageGuard::WritePageGuard(BufferPool* pool, uint32_t shard_idx, FrameID frame_id,
                               PageID page_id) noexcept
    : pool_(pool), shard_idx_(shard_idx), frame_id_(frame_id), page_id_(page_id), dirty_(true)
{}

WritePageGuard::~WritePageGuard()
{
    drop();
}

WritePageGuard::WritePageGuard(WritePageGuard&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr))
    , shard_idx_(other.shard_idx_)
    , frame_id_(other.frame_id_)
    , page_id_(std::exchange(other.page_id_, INVALID_PAGE_ID))
    , dirty_(other.dirty_)
{}

WritePageGuard& WritePageGuard::operator=(WritePageGuard&& other) noexcept
{
    if (this != &other) {
        drop();
        pool_ = std::exchange(other.pool_, nullptr);
        shard_idx_ = other.shard_idx_;
        frame_id_ = other.frame_id_;
        page_id_ = std::exchange(other.page_id_, INVALID_PAGE_ID);
        dirty_ = other.dirty_;
    }
    return *this;
}

std::span<std::byte, PAGE_SIZE> WritePageGuard::data() noexcept
{
    dirty_ = true;
    return pool_->shards_[shard_idx_]->frames[frame_id_].data;
}

std::span<const std::byte, PAGE_SIZE> WritePageGuard::const_data() const noexcept
{
    return pool_->shards_[shard_idx_]->frames[frame_id_].data;
}

void WritePageGuard::drop() noexcept
{
    if (pool_ != nullptr) {
        pool_->release_write(shard_idx_, frame_id_, dirty_);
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
    , pool_id_(g_next_pool_id.fetch_add(1, std::memory_order_relaxed))
    , total_frames_(pool_size == 0 ? 1 : pool_size)
{
    const std::size_t num_shards = compute_num_shards(total_frames_);
    shard_mask_ = num_shards - 1;
    shards_.reserve(num_shards);

    const std::size_t base = total_frames_ / num_shards;
    const std::size_t rem = total_frames_ % num_shards;
    for (std::size_t i = 0; i < num_shards; ++i) {
        const std::size_t shard_frames = base + (i < rem ? 1 : 0);
        shards_.push_back(std::make_unique<Shard>(shard_frames));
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

    update_page_checksum_for_io(frame.page_id, frame.data);

    if (auto res = disk_manager_->write_page(frame.page_id, frame.data); !res) {
        return res;
    }
    frame.is_dirty.store(false, std::memory_order_release);
    return {};
}

std::optional<FrameID> BufferPool::select_clock_victim_locked(Shard& shard)
{
    const std::size_t n = shard.frames.size();
    for (std::size_t scanned = 0; scanned < 2 * n; ++scanned) {
        const std::size_t idx = shard.clock_hand;
        shard.clock_hand = (shard.clock_hand + 1) % n;

        Frame& candidate = shard.frames[idx];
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

Result<FrameID> BufferPool::acquire_free_or_evict(Shard& shard, std::unique_lock<std::mutex>& lock)
{
    if (!shard.free_list.empty()) {
        const FrameID fid = shard.free_list.back();
        shard.free_list.pop_back();
        return fid;
    }

    std::optional<FrameID> victim_fid;
    if (policy_ == ReplacementPolicy::ARC) {
        if (auto evicted = shard.arc_replacer.evict()) {
            victim_fid = evicted->first;
        }
    } else {
        victim_fid = select_clock_victim_locked(shard);
    }

    if (!victim_fid) {
        return make_error(ErrorCode::OutOfMemory,
                          "BufferPool full: all frames in shard are currently pinned");
    }

    const FrameID fid = *victim_fid;
    Frame& candidate = shard.frames[fid];
    const PageID old_pid = candidate.page_id;

    // Publish EVICTING state before re-checking pin_count so lock-free readers cannot race.
    candidate.atomic_state.store(static_cast<uint8_t>(FrameState::EVICTING),
                                 std::memory_order_seq_cst);
    if (candidate.pin_count.load(std::memory_order_seq_cst) > 0) {
        candidate.atomic_state.store(static_cast<uint8_t>(candidate.state),
                                     std::memory_order_release);
        if (policy_ == ReplacementPolicy::ARC) {
            shard.arc_replacer.set_evictable(fid, false);
        }
        return make_error(ErrorCode::OutOfMemory,
                          "BufferPool shard victim concurrently pinned");
    }

    if (candidate.is_dirty.load(std::memory_order_acquire) && old_pid != INVALID_PAGE_ID) {
        candidate.state = FrameState::EVICTING;
        candidate.pin_count.store(1, std::memory_order_release);
        if (policy_ == ReplacementPolicy::ARC) {
            shard.arc_replacer.set_evictable(fid, false);
        }

        lock.unlock();
        auto flush_res = flush_frame_unlocked(candidate);
        lock.lock();

        if (!flush_res) {
            candidate.state = FrameState::READY;
            candidate.atomic_state.store(static_cast<uint8_t>(FrameState::READY),
                                         std::memory_order_release);
            candidate.pin_count.store(0, std::memory_order_release);
            if (policy_ == ReplacementPolicy::ARC) {
                shard.arc_replacer.set_evictable(fid, true);
            }
            shard.io_cv.notify_all();
            return std::unexpected(flush_res.error());
        }
        shard.page_table.erase(old_pid);
        eviction_count_.fetch_add(1, std::memory_order_relaxed);
    } else if (old_pid != INVALID_PAGE_ID) {
        shard.page_table.erase(old_pid);
        eviction_count_.fetch_add(1, std::memory_order_relaxed);
    }

    candidate.page_id = INVALID_PAGE_ID;
    candidate.atomic_page_id.store(INVALID_PAGE_ID, std::memory_order_release);
    candidate.is_dirty.store(false, std::memory_order_release);
    candidate.state = FrameState::FREE;
    candidate.atomic_state.store(static_cast<uint8_t>(FrameState::FREE),
                                 std::memory_order_release);
    candidate.pin_count.store(0, std::memory_order_release);
    return fid;
}

Result<FrameID> BufferPool::fetch_frame(Shard& shard, PageID page_id)
{
    if (page_id == INVALID_PAGE_ID) {
        return make_error(ErrorCode::InvalidArgument, "Cannot fetch INVALID_PAGE_ID");
    }

    std::unique_lock lock(shard.mutex);
    while (true) {
        if (auto found = shard.page_table.find(page_id); found.has_value()) {
            const FrameID fid = *found;
            Frame& frame = shard.frames[fid];

            if (frame.state == FrameState::EVICTING) {
                shard.io_cv.wait(lock, [&] { return frame.state != FrameState::EVICTING; });
                continue;
            }

            frame.pin_count.fetch_add(1, std::memory_order_acq_rel);
            frame.ref_bit = true;
            if (policy_ == ReplacementPolicy::ARC) {
                shard.arc_replacer.set_evictable(fid, false);
            }

            if (frame.state == FrameState::LOADING) {
                shard.io_cv.wait(lock, [&] { return frame.state != FrameState::LOADING; });
                if (frame.io_failed || frame.page_id != page_id) {
                    if (frame.pin_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        if (frame.state == FrameState::FREE) {
                            frame.page_id = INVALID_PAGE_ID;
                            frame.atomic_page_id.store(INVALID_PAGE_ID, std::memory_order_release);
                            shard.free_list.push_back(fid);
                        } else if (policy_ == ReplacementPolicy::ARC) {
                            shard.arc_replacer.set_evictable(fid, true);
                        }
                    }
                    return make_error(ErrorCode::IOError, "Concurrent page load failed");
                }
            }

            if (policy_ == ReplacementPolicy::ARC) {
                shard.arc_replacer.record_access(fid, page_id);
                shard.arc_replacer.set_evictable(fid, false);
            }
            hit_count_.fetch_add(1, std::memory_order_relaxed);
            return fid;
        }

        miss_count_.fetch_add(1, std::memory_order_relaxed);
        auto victim = acquire_free_or_evict(shard, lock);
        if (!victim) {
            return std::unexpected(victim.error());
        }

        // Re-check if another thread raced to load page_id while we flushed a dirty victim.
        if (shard.page_table.find(page_id).has_value()) {
            shard.free_list.push_back(*victim);
            continue;
        }

        const FrameID fid = *victim;
        Frame& frame = shard.frames[fid];
        frame.page_id = page_id;
        frame.atomic_page_id.store(page_id, std::memory_order_release);
        frame.pin_count.store(1, std::memory_order_release);
        frame.is_dirty.store(false, std::memory_order_release);
        frame.ref_bit = true;
        frame.io_failed = false;
        frame.state = FrameState::LOADING;
        frame.atomic_state.store(static_cast<uint8_t>(FrameState::LOADING),
                                 std::memory_order_release);
        shard.page_table.insert(page_id, fid);

        lock.unlock();
        auto read_res = disk_manager_->read_page(page_id, frame.data);
        if (read_res && !verify_page_checksum_for_io(page_id, frame.data)) {
            read_res = make_error(ErrorCode::CorruptPage,
                                  "Page checksum mismatch on page " + std::to_string(page_id));
        }
        lock.lock();

        if (!read_res) {
            frame.io_failed = true;
            frame.state = FrameState::FREE;
            frame.atomic_state.store(static_cast<uint8_t>(FrameState::FREE),
                                     std::memory_order_release);
            shard.page_table.erase(page_id);
            if (frame.pin_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                frame.page_id = INVALID_PAGE_ID;
                frame.atomic_page_id.store(INVALID_PAGE_ID, std::memory_order_release);
                shard.free_list.push_back(fid);
            }
            shard.io_cv.notify_all();
            return std::unexpected(read_res.error());
        }

        frame.state = FrameState::READY;
        frame.atomic_state.store(static_cast<uint8_t>(FrameState::READY),
                                 std::memory_order_release);
        if (policy_ == ReplacementPolicy::ARC) {
            shard.arc_replacer.record_access(fid, page_id);
            shard.arc_replacer.set_evictable(fid, false);
        }
        shard.io_cv.notify_all();
        return fid;
    }
}

Result<ReadPageGuard> BufferPool::fetch_page_read(PageID page_id)
{
    if (page_id == INVALID_PAGE_ID) {
        return make_error(ErrorCode::InvalidArgument, "Cannot fetch INVALID_PAGE_ID");
    }

    // Thread-local optimistic hot-page fast path (bypasses shard mutex on repeated reads).
    auto& slot = t_hot_cache[page_id & (kTlsCacheSize - 1)];
    if (slot.pool == this && slot.pool_id == pool_id_ && slot.page_id == page_id) {
        Frame& frame = shards_[slot.shard_idx]->frames[slot.frame_id];
        if (frame.atomic_state.load(std::memory_order_acquire) ==
                static_cast<uint8_t>(FrameState::READY) &&
            frame.atomic_page_id.load(std::memory_order_acquire) == page_id) {
            if (policy_ == ReplacementPolicy::CLOCK) {
                frame.pin_count.fetch_add(1, std::memory_order_seq_cst);
                if (frame.atomic_state.load(std::memory_order_seq_cst) ==
                        static_cast<uint8_t>(FrameState::READY) &&
                    frame.atomic_page_id.load(std::memory_order_seq_cst) == page_id) {
                    frame.ref_bit = true;
                    hit_count_.fetch_add(1, std::memory_order_relaxed);
                    frame.latch.lock_shared();
                    return ReadPageGuard(this, slot.shard_idx, slot.frame_id, page_id);
                }
                frame.pin_count.fetch_sub(1, std::memory_order_acq_rel);
            } else {
                // For ARC, only increment lock-free when already pinned (> 0) so arc_replacer stays exact.
                uint32_t cur = frame.pin_count.load(std::memory_order_acquire);
                while (cur > 0) {
                    if (frame.pin_count.compare_exchange_weak(cur, cur + 1,
                                                              std::memory_order_seq_cst,
                                                              std::memory_order_relaxed)) {
                        if (frame.atomic_state.load(std::memory_order_seq_cst) ==
                                static_cast<uint8_t>(FrameState::READY) &&
                            frame.atomic_page_id.load(std::memory_order_seq_cst) == page_id) {
                            hit_count_.fetch_add(1, std::memory_order_relaxed);
                            frame.latch.lock_shared();
                            return ReadPageGuard(this, slot.shard_idx, slot.frame_id, page_id);
                        }
                        frame.pin_count.fetch_sub(1, std::memory_order_acq_rel);
                        break;
                    }
                }
            }
        }
    }

    const uint32_t sidx = shard_index(page_id);
    Shard& shard = *shards_[sidx];
    auto fid = fetch_frame(shard, page_id);
    if (!fid) {
        return std::unexpected(fid.error());
    }
    slot = TlsCacheSlot{this, pool_id_, page_id, sidx, *fid};
    shard.frames[*fid].latch.lock_shared();
    return ReadPageGuard(this, sidx, *fid, page_id);
}

Result<WritePageGuard> BufferPool::fetch_page_write(PageID page_id)
{
    const uint32_t sidx = shard_index(page_id);
    Shard& shard = *shards_[sidx];
    auto fid = fetch_frame(shard, page_id);
    if (!fid) {
        return std::unexpected(fid.error());
    }
    shard.frames[*fid].latch.lock();
    return WritePageGuard(this, sidx, *fid, page_id);
}

Result<std::optional<ReadPageGuard>> BufferPool::try_fetch_page_read(PageID page_id)
{
    const uint32_t sidx = shard_index(page_id);
    Shard& shard = *shards_[sidx];
    auto fid = fetch_frame(shard, page_id);
    if (!fid) {
        return std::unexpected(fid.error());
    }
    if (!shard.frames[*fid].latch.try_lock_shared()) {
        std::lock_guard lock(shard.mutex);
        unpin_frame_locked(shard, *fid);
        return std::optional<ReadPageGuard>{std::nullopt};
    }
    return std::optional<ReadPageGuard>{ReadPageGuard(this, sidx, *fid, page_id)};
}

Result<std::optional<WritePageGuard>> BufferPool::try_fetch_page_write(PageID page_id)
{
    const uint32_t sidx = shard_index(page_id);
    Shard& shard = *shards_[sidx];
    auto fid = fetch_frame(shard, page_id);
    if (!fid) {
        return std::unexpected(fid.error());
    }
    if (!shard.frames[*fid].latch.try_lock()) {
        std::lock_guard lock(shard.mutex);
        unpin_frame_locked(shard, *fid);
        return std::optional<WritePageGuard>{std::nullopt};
    }
    return std::optional<WritePageGuard>{WritePageGuard(this, sidx, *fid, page_id)};
}

Result<WritePageGuard> BufferPool::new_page(PageID& out_page_id)
{
    while (true) {
        PageID pid = INVALID_PAGE_ID;
        {
            std::lock_guard rlock(reusable_mutex_);
            while (!reusable_pages_.empty()) {
                const PageID cand = reusable_pages_.back();
                reusable_pages_.pop_back();
                if (cand != CATALOG_PAGE_ID && cand != INVALID_PAGE_ID) {
                    pid = cand;
                    break;
                }
            }
        }

        const bool from_reusable = (pid != INVALID_PAGE_ID);
        if (!from_reusable) {
            auto alloc = disk_manager_->allocate_page();
            if (!alloc) {
                return std::unexpected(alloc.error());
            }
            pid = *alloc;
        }

        const uint32_t sidx = shard_index(pid);
        Shard& shard = *shards_[sidx];
        std::unique_lock lock(shard.mutex);

        if (shard.page_table.find(pid).has_value()) {
            if (from_reusable) {
                continue;
            }
            return make_error(ErrorCode::IOError, "Allocated PageID already present in BufferPool");
        }

        auto victim = acquire_free_or_evict(shard, lock);
        if (!victim) {
            if (from_reusable) {
                lock.unlock();
                std::lock_guard rlock(reusable_mutex_);
                reusable_pages_.push_back(pid);
            }
            return std::unexpected(victim.error());
        }

        const FrameID fid = *victim;
        Frame& frame = shard.frames[fid];
        std::memset(frame.data.data(), 0, PAGE_SIZE);
        frame.page_id = pid;
        frame.atomic_page_id.store(pid, std::memory_order_release);
        frame.pin_count.store(1, std::memory_order_release);
        frame.is_dirty.store(true, std::memory_order_release);
        frame.ref_bit = true;
        frame.io_failed = false;
        frame.latch.lock();
        frame.state = FrameState::READY;
        frame.atomic_state.store(static_cast<uint8_t>(FrameState::READY),
                                 std::memory_order_release);
        shard.page_table.insert(pid, fid);

        if (policy_ == ReplacementPolicy::ARC) {
            shard.arc_replacer.record_access(fid, pid);
            shard.arc_replacer.set_evictable(fid, false);
        }

        out_page_id = pid;
        shard.io_cv.notify_all();
        lock.unlock();

        return WritePageGuard(this, sidx, fid, pid);
    }
}

Result<void> BufferPool::flush_page(PageID page_id)
{
    const uint32_t sidx = shard_index(page_id);
    Shard& shard = *shards_[sidx];
    FrameID fid = 0;
    {
        std::unique_lock lock(shard.mutex);
        while (true) {
            auto found = shard.page_table.find(page_id);
            if (!found.has_value()) {
                return {};
            }
            fid = *found;
            Frame& frame = shard.frames[fid];
            if (frame.state == FrameState::LOADING || frame.state == FrameState::EVICTING) {
                shard.io_cv.wait(lock, [&] {
                    return frame.state != FrameState::LOADING &&
                           frame.state != FrameState::EVICTING;
                });
                continue;
            }
            break;
        }
        shard.frames[fid].pin_count.fetch_add(1, std::memory_order_acq_rel);
        if (policy_ == ReplacementPolicy::ARC) {
            shard.arc_replacer.set_evictable(fid, false);
        }
    }

    Result<void> res{};
    {
        std::shared_lock page_lock(shard.frames[fid].latch);
        res = flush_frame_unlocked(shard.frames[fid]);
    }

    {
        std::lock_guard lock(shard.mutex);
        unpin_frame_locked(shard, fid);
    }
    return res;
}

Result<void> BufferPool::flush_all()
{
    std::vector<PageID> dirty_pages;
    dirty_pages.reserve(total_frames_);
    for (const auto& shard_ptr : shards_) {
        std::lock_guard lock(shard_ptr->mutex);
        for (const auto& frame : shard_ptr->frames) {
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
    std::size_t count = 0;
    for (const auto& shard_ptr : shards_) {
        std::lock_guard lock(shard_ptr->mutex);
        for (const auto& frame : shard_ptr->frames) {
            if (frame.pin_count.load(std::memory_order_acquire) > 0) {
                ++count;
            }
        }
    }
    return count;
}

uint32_t BufferPool::pin_count(PageID page_id) const noexcept
{
    const Shard& shard = *shards_[shard_index(page_id)];
    std::lock_guard lock(shard.mutex);
    auto found = shard.page_table.find(page_id);
    if (!found.has_value()) {
        return 0;
    }
    return shard.frames[*found].pin_count.load(std::memory_order_acquire);
}

void BufferPool::reclaim_pages(std::span<const PageID> pages)
{
    std::vector<PageID> reclaimed;
    reclaimed.reserve(pages.size());
    for (PageID pid : pages) {
        if (pid == CATALOG_PAGE_ID || pid == INVALID_PAGE_ID) {
            continue;
        }
        Shard& shard = *shards_[shard_index(pid)];
        bool can_reuse = true;
        {
            std::lock_guard lock(shard.mutex);
            if (auto found = shard.page_table.find(pid); found.has_value()) {
                const FrameID fid = *found;
                Frame& frame = shard.frames[fid];
                if (frame.state == FrameState::READY &&
                    frame.pin_count.load(std::memory_order_acquire) == 0) {
                    shard.page_table.erase(pid);
                    if (policy_ == ReplacementPolicy::ARC) {
                        shard.arc_replacer.remove(fid);
                    }
                    frame.page_id = INVALID_PAGE_ID;
                    frame.atomic_page_id.store(INVALID_PAGE_ID, std::memory_order_release);
                    frame.is_dirty.store(false, std::memory_order_release);
                    frame.state = FrameState::FREE;
                    frame.atomic_state.store(static_cast<uint8_t>(FrameState::FREE),
                                             std::memory_order_release);
                    shard.free_list.push_back(fid);
                } else {
                    can_reuse = false;
                }
            }
        }
        if (can_reuse) {
            reclaimed.push_back(pid);
        }
    }

    if (!reclaimed.empty()) {
        std::lock_guard rlock(reusable_mutex_);
        for (PageID pid : reclaimed) {
            if (std::find(reusable_pages_.begin(), reusable_pages_.end(), pid) ==
                reusable_pages_.end()) {
                reusable_pages_.push_back(pid);
            }
        }
    }
}

std::vector<PageID> BufferPool::snapshot_reusable_pages() const
{
    std::lock_guard rlock(reusable_mutex_);
    return reusable_pages_;
}

void BufferPool::set_reusable_pages(std::vector<PageID> pages)
{
    std::lock_guard rlock(reusable_mutex_);
    reusable_pages_ = std::move(pages);
}

std::size_t BufferPool::reusable_page_count() const noexcept
{
    std::lock_guard rlock(reusable_mutex_);
    return reusable_pages_.size();
}

void BufferPool::unpin_frame_locked(Shard& shard, FrameID frame_id) noexcept
{
    Frame& frame = shard.frames[frame_id];
    const uint32_t prev = frame.pin_count.fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 1 && frame.state == FrameState::READY && policy_ == ReplacementPolicy::ARC) {
        shard.arc_replacer.set_evictable(frame_id, true);
    }
}

void BufferPool::release_read(uint32_t shard_idx, FrameID frame_id) noexcept
{
    Shard& shard = *shards_[shard_idx];
    Frame& frame = shard.frames[frame_id];
    frame.latch.unlock_shared();
    if (policy_ == ReplacementPolicy::CLOCK) {
        frame.pin_count.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }
    uint32_t cur = frame.pin_count.load(std::memory_order_acquire);
    while (cur > 1) {
        if (frame.pin_count.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel,
                                                  std::memory_order_relaxed)) {
            return;
        }
    }
    std::lock_guard lock(shard.mutex);
    unpin_frame_locked(shard, frame_id);
}

void BufferPool::release_write(uint32_t shard_idx, FrameID frame_id, bool mark_dirty) noexcept
{
    Shard& shard = *shards_[shard_idx];
    Frame& frame = shard.frames[frame_id];
    if (mark_dirty) {
        frame.is_dirty.store(true, std::memory_order_release);
    }
    frame.latch.unlock();
    std::lock_guard lock(shard.mutex);
    unpin_frame_locked(shard, frame_id);
}

} // namespace tinydb::storage
