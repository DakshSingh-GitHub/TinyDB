#include "tinydb/storage/arc_replacer.hpp"

#include <algorithm>

namespace tinydb::storage {

ARCReplacer::ARCReplacer(std::size_t capacity)
    : capacity_(capacity == 0 ? 1 : capacity)
{}

void ARCReplacer::replace_ghost_trim(bool in_b2)
{
    const std::size_t l1_size = t1_.size() + b1_.size();
    if (l1_size == capacity_) {
        if (t1_.size() < capacity_ && !b1_.empty()) {
            const PageID lru_pid = b1_.back();
            b1_.pop_back();
            b1_map_.erase(lru_pid);
        }
    } else if (l1_size < capacity_) {
        const std::size_t total = t1_.size() + t2_.size() + b1_.size() + b2_.size();
        if (total >= 2 * capacity_) {
            if (!b2_.empty() && (in_b2 || b1_.empty())) {
                const PageID lru_pid = b2_.back();
                b2_.pop_back();
                b2_map_.erase(lru_pid);
            } else if (!b1_.empty()) {
                const PageID lru_pid = b1_.back();
                b1_.pop_back();
                b1_map_.erase(lru_pid);
            }
        }
    }
}

void ARCReplacer::record_access(FrameID frame_id, PageID page_id)
{
    std::lock_guard lock(mutex_);

    if (auto it = frames_.find(frame_id); it != frames_.end()) {
        FrameMeta& meta = it->second;
        if (meta.page_id == page_id) {
            // Cache hit in T1 or T2: promote to MRU of T2.
            if (meta.list == ListType::T1) {
                t1_.erase(meta.iter);
                t2_.push_front(frame_id);
                meta.list = ListType::T2;
                meta.iter = t2_.begin();
            } else {
                t2_.splice(t2_.begin(), t2_, meta.iter);
            }
            return;
        }
        // Frame was reassigned to a different page without remove(); clean up old entry.
        if (meta.evictable) {
            --evictable_count_;
        }
        if (meta.list == ListType::T1) {
            t1_.erase(meta.iter);
        } else {
            t2_.erase(meta.iter);
        }
        frames_.erase(it);
    }

    // Check ghost lists B1 and B2.
    if (auto b1_it = b1_map_.find(page_id); b1_it != b1_map_.end()) {
        const std::size_t delta =
            b1_.empty() ? 1 : std::max<std::size_t>(1, b2_.size() / b1_.size());
        p_ = std::min(capacity_, p_ + delta);

        b1_.erase(b1_it->second);
        b1_map_.erase(b1_it);

        t2_.push_front(frame_id);
        frames_[frame_id] = FrameMeta{frame_id, page_id, ListType::T2, false, t2_.begin()};
        return;
    }

    if (auto b2_it = b2_map_.find(page_id); b2_it != b2_map_.end()) {
        const std::size_t delta =
            b2_.empty() ? 1 : std::max<std::size_t>(1, b1_.size() / b2_.size());
        p_ = (p_ > delta) ? (p_ - delta) : 0;

        b2_.erase(b2_it->second);
        b2_map_.erase(b2_it);

        t2_.push_front(frame_id);
        frames_[frame_id] = FrameMeta{frame_id, page_id, ListType::T2, false, t2_.begin()};
        return;
    }

    // Brand new page: trim ghosts if needed and insert at MRU of T1.
    replace_ghost_trim(false);
    t1_.push_front(frame_id);
    frames_[frame_id] = FrameMeta{frame_id, page_id, ListType::T1, false, t1_.begin()};
}

void ARCReplacer::set_evictable(FrameID frame_id, bool evictable)
{
    std::lock_guard lock(mutex_);
    auto it = frames_.find(frame_id);
    if (it == frames_.end()) {
        return;
    }
    if (it->second.evictable != evictable) {
        it->second.evictable = evictable;
        if (evictable) {
            ++evictable_count_;
        } else if (evictable_count_ > 0) {
            --evictable_count_;
        }
    }
}

std::optional<std::pair<FrameID, PageID>> ARCReplacer::evict_from(std::list<FrameID>& lst,
                                                                  bool is_t1)
{
    for (auto rit = lst.rbegin(); rit != lst.rend(); ++rit) {
        const FrameID fid = *rit;
        auto meta_it = frames_.find(fid);
        if (meta_it == frames_.end() || !meta_it->second.evictable) {
            continue;
        }
        const PageID pid = meta_it->second.page_id;
        lst.erase(meta_it->second.iter);
        frames_.erase(meta_it);
        if (evictable_count_ > 0) {
            --evictable_count_;
        }

        if (is_t1) {
            if (b1_map_.find(pid) == b1_map_.end()) {
                while (b1_.size() >= capacity_) {
                    const PageID drop_pid = b1_.back();
                    b1_.pop_back();
                    b1_map_.erase(drop_pid);
                }
                b1_.push_front(pid);
                b1_map_[pid] = b1_.begin();
            }
        } else {
            if (b2_map_.find(pid) == b2_map_.end()) {
                while (b2_.size() >= capacity_) {
                    const PageID drop_pid = b2_.back();
                    b2_.pop_back();
                    b2_map_.erase(drop_pid);
                }
                b2_.push_front(pid);
                b2_map_[pid] = b2_.begin();
            }
        }
        return std::make_pair(fid, pid);
    }
    return std::nullopt;
}

std::optional<std::pair<FrameID, PageID>> ARCReplacer::evict()
{
    std::lock_guard lock(mutex_);
    if (evictable_count_ == 0) {
        return std::nullopt;
    }

    const bool prefer_t1 = !t1_.empty() && t1_.size() > p_;
    if (prefer_t1) {
        if (auto res = evict_from(t1_, true)) {
            return res;
        }
        return evict_from(t2_, false);
    }

    if (auto res = evict_from(t2_, false)) {
        return res;
    }
    return evict_from(t1_, true);
}

void ARCReplacer::remove(FrameID frame_id)
{
    std::lock_guard lock(mutex_);
    auto it = frames_.find(frame_id);
    if (it == frames_.end()) {
        return;
    }
    if (it->second.evictable && evictable_count_ > 0) {
        --evictable_count_;
    }
    if (it->second.list == ListType::T1) {
        t1_.erase(it->second.iter);
    } else {
        t2_.erase(it->second.iter);
    }
    frames_.erase(it);
}

std::size_t ARCReplacer::evictable_count() const
{
    std::lock_guard lock(mutex_);
    return evictable_count_;
}

std::size_t ARCReplacer::target_p() const
{
    std::lock_guard lock(mutex_);
    return p_;
}

} // namespace tinydb::storage
