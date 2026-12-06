#pragma once

#include <cstddef>
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>

#include "tinydb/common/types.hpp"

namespace tinydb::storage {

/**
 * Thread-safe Adaptive Replacement Cache (ARC) page replacement policy.
 * Balances recency (T1) and frequency (T2) using ghost lists (B1, B2)
 * and a dynamic adaptation parameter p.
 */
class ARCReplacer {
public:
    explicit ARCReplacer(std::size_t capacity);

    ARCReplacer(const ARCReplacer&) = delete;
    ARCReplacer& operator=(const ARCReplacer&) = delete;

    // Records a page access for a frame currently resident in the buffer pool.
    void record_access(FrameID frame_id, PageID page_id);

    // Marks a resident frame as evictable (unpinned) or non-evictable (pinned).
    void set_evictable(FrameID frame_id, bool evictable);

    // Selects and removes an evictable victim frame, recording its PageID in B1 or B2.
    [[nodiscard]] std::optional<std::pair<FrameID, PageID>> evict();

    // Removes a frame from T1/T2 without adding it to ghost lists (e.g., on I/O failure).
    void remove(FrameID frame_id);

    [[nodiscard]] std::size_t evictable_count() const;
    [[nodiscard]] std::size_t target_p() const;
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    enum class ListType : uint8_t { T1, T2 };

    struct FrameMeta {
        FrameID frame_id{0};
        PageID page_id{INVALID_PAGE_ID};
        ListType list{ListType::T1};
        bool evictable{false};
        std::list<FrameID>::iterator iter;
    };

    void replace_ghost_trim(bool in_b2);
    [[nodiscard]] std::optional<std::pair<FrameID, PageID>> evict_from(std::list<FrameID>& lst,
                                                                       bool is_t1);

    std::size_t capacity_;
    std::size_t p_{0};
    std::size_t evictable_count_{0};

    // Front = MRU, Back = LRU
    std::list<FrameID> t1_;
    std::list<FrameID> t2_;
    std::list<PageID> b1_;
    std::list<PageID> b2_;

    std::unordered_map<FrameID, FrameMeta> frames_;
    std::unordered_map<PageID, std::list<PageID>::iterator> b1_map_;
    std::unordered_map<PageID, std::list<PageID>::iterator> b2_map_;

    mutable std::mutex mutex_;
};

} // namespace tinydb::storage
