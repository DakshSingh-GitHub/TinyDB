#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"

namespace tinydb::transaction {

enum class LockMode : uint8_t {
    IS = 0,
    IX = 1,
    S = 2,
    SIX = 3,
    X = 4,
};

enum class LockGranularity : uint8_t {
    DATABASE = 0,
    TABLE = 1,
    PAGE = 2,
    TUPLE = 3,
};

struct LockResource {
    LockGranularity granularity{LockGranularity::TUPLE};
    uint64_t oid{0};
    RID rid{};

    [[nodiscard]] static constexpr LockResource database() noexcept
    {
        return LockResource{LockGranularity::DATABASE, 0, RID{}};
    }
    [[nodiscard]] static constexpr LockResource table(uint64_t table_oid) noexcept
    {
        return LockResource{LockGranularity::TABLE, table_oid, RID{}};
    }
    [[nodiscard]] static constexpr LockResource page(PageID page_id) noexcept
    {
        return LockResource{LockGranularity::PAGE, static_cast<uint64_t>(page_id), RID{}};
    }
    [[nodiscard]] static constexpr LockResource tuple(RID r) noexcept
    {
        return LockResource{LockGranularity::TUPLE, 0, r};
    }

    constexpr bool operator==(const LockResource& other) const noexcept
    {
        return granularity == other.granularity && oid == other.oid && rid == other.rid;
    }
};

struct LockResourceHash {
    std::size_t operator()(const LockResource& r) const noexcept
    {
        std::size_t h = static_cast<std::size_t>(r.granularity) * 0x9e3779b97f4a7c15ULL;
        h ^= std::hash<uint64_t>{}(r.oid) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<uint32_t>{}(r.rid.page_id) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<uint16_t>{}(r.rid.slot_id) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

// Hash-based lock table with dynamic resizing, hierarchical intent locks (IS/IX/S/SIX/X),
// lock upgrades, and Wait-For Graph (WFG) deadlock detection.
class LockManager {
public:
    explicit LockManager(std::size_t initial_buckets = 64);
    ~LockManager() = default;

    LockManager(const LockManager&) = delete;
    LockManager& operator=(const LockManager&) = delete;

    [[nodiscard]] static bool is_compatible(LockMode held, LockMode requested) noexcept;
    [[nodiscard]] static bool is_stronger_or_equal(LockMode held, LockMode requested) noexcept;
    [[nodiscard]] static LockMode combine_modes(LockMode a, LockMode b) noexcept;

    [[nodiscard]] Result<void> lock(
        TxnID txn_id, const LockResource& resource, LockMode mode,
        std::chrono::milliseconds timeout = std::chrono::milliseconds(5000));

    [[nodiscard]] Result<void> unlock(TxnID txn_id, const LockResource& resource);
    void unlock_all(TxnID txn_id);

    [[nodiscard]] bool holds_lock(TxnID txn_id, const LockResource& resource,
                                  LockMode min_mode = LockMode::IS) const;

    // Diagnostics / testing helpers
    [[nodiscard]] std::size_t bucket_count() const;
    [[nodiscard]] std::size_t resource_count() const;
    [[nodiscard]] std::vector<std::pair<TxnID, TxnID>> wait_for_edges() const;

private:
    struct LockRequest {
        TxnID txn_id{INVALID_TXN_ID};
        LockMode mode{LockMode::S};
        bool granted{false};
    };

    struct LockRequestQueue {
        std::list<LockRequest> requests;
        std::condition_variable cv;
        bool upgrading{false};
    };

    struct HashEntry {
        LockResource resource;
        std::unique_ptr<LockRequestQueue> queue;
    };

    LockRequestQueue& get_or_create_queue_locked(const LockResource& resource);
    LockRequestQueue* find_queue_locked(const LockResource& resource) const;
    void erase_queue_if_empty_locked(const LockResource& resource);
    void rehash_locked(std::size_t new_bucket_count);

    [[nodiscard]] bool can_grant_locked(const LockRequestQueue& queue, LockMode mode,
                                        TxnID requester) const noexcept;
    [[nodiscard]] std::optional<TxnID> detect_deadlock_victim_locked(TxnID start_txn) const;

    mutable std::mutex mutex_;
    std::vector<std::list<HashEntry>> buckets_;
    std::size_t num_entries_{0};

    std::unordered_map<TxnID, std::vector<LockResource>> txn_locks_;
    std::unordered_map<TxnID, std::unordered_set<TxnID>> waits_for_;
    std::unordered_set<TxnID> deadlock_victims_;
};

} // namespace tinydb::transaction
