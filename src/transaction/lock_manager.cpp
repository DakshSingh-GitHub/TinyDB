#include "tinydb/transaction/lock_manager.hpp"

#include <algorithm>
#include <array>

namespace tinydb::transaction {

namespace {

constexpr std::array<std::array<bool, 5>, 5> kCompatMatrix = {{
    // Requested:  IS     IX      S     SIX     X
    /* Held IS  */ {true, true, true, true, false},
    /* Held IX  */ {true, true, false, false, false},
    /* Held S   */ {true, false, true, false, false},
    /* Held SIX */ {true, false, false, false, false},
    /* Held X   */ {false, false, false, false, false},
}};

constexpr std::array<std::array<LockMode, 5>, 5> kCombineMatrix = {{
    //           IS             IX             S              SIX            X
    /* IS  */ {LockMode::IS, LockMode::IX, LockMode::S, LockMode::SIX, LockMode::X},
    /* IX  */ {LockMode::IX, LockMode::IX, LockMode::SIX, LockMode::SIX, LockMode::X},
    /* S   */ {LockMode::S, LockMode::SIX, LockMode::S, LockMode::SIX, LockMode::X},
    /* SIX */ {LockMode::SIX, LockMode::SIX, LockMode::SIX, LockMode::SIX, LockMode::X},
    /* X   */ {LockMode::X, LockMode::X, LockMode::X, LockMode::X, LockMode::X},
}};

} // namespace

LockManager::LockManager(std::size_t initial_buckets)
    : buckets_(initial_buckets == 0 ? 16 : initial_buckets)
{}

bool LockManager::is_compatible(LockMode held, LockMode requested) noexcept
{
    return kCompatMatrix[static_cast<std::size_t>(held)][static_cast<std::size_t>(requested)];
}

LockMode LockManager::combine_modes(LockMode a, LockMode b) noexcept
{
    return kCombineMatrix[static_cast<std::size_t>(a)][static_cast<std::size_t>(b)];
}

bool LockManager::is_stronger_or_equal(LockMode held, LockMode requested) noexcept
{
    return combine_modes(held, requested) == held;
}

LockManager::LockRequestQueue& LockManager::get_or_create_queue_locked(
    const LockResource& resource)
{
    if (num_entries_ * 2 > buckets_.size() * 3) {
        rehash_locked(buckets_.size() * 2 + 1);
    }
    const std::size_t idx = LockResourceHash{}(resource) % buckets_.size();
    for (auto& entry : buckets_[idx]) {
        if (entry.resource == resource) {
            return *entry.queue;
        }
    }
    buckets_[idx].push_back(HashEntry{resource, std::make_unique<LockRequestQueue>()});
    ++num_entries_;
    return *buckets_[idx].back().queue;
}

LockManager::LockRequestQueue* LockManager::find_queue_locked(const LockResource& resource) const
{
    const std::size_t idx = LockResourceHash{}(resource) % buckets_.size();
    for (const auto& entry : buckets_[idx]) {
        if (entry.resource == resource) {
            return entry.queue.get();
        }
    }
    return nullptr;
}

void LockManager::erase_queue_if_empty_locked(const LockResource& resource)
{
    const std::size_t idx = LockResourceHash{}(resource) % buckets_.size();
    auto& bucket = buckets_[idx];
    for (auto it = bucket.begin(); it != bucket.end(); ++it) {
        if (it->resource == resource) {
            if (it->queue->requests.empty() && !it->queue->upgrading) {
                bucket.erase(it);
                if (num_entries_ > 0) {
                    --num_entries_;
                }
            }
            return;
        }
    }
}

void LockManager::rehash_locked(std::size_t new_bucket_count)
{
    std::vector<std::list<HashEntry>> new_buckets(new_bucket_count);
    const LockResourceHash hasher{};
    for (auto& bucket : buckets_) {
        for (auto& entry : bucket) {
            const std::size_t idx = hasher(entry.resource) % new_bucket_count;
            new_buckets[idx].push_back(std::move(entry));
        }
    }
    buckets_ = std::move(new_buckets);
}

bool LockManager::can_grant_locked(const LockRequestQueue& queue, LockMode mode,
                                   TxnID requester) const noexcept
{
    bool requester_is_holder = false;
    for (const auto& req : queue.requests) {
        if (req.txn_id == requester && req.granted) {
            requester_is_holder = true;
            break;
        }
    }
    for (const auto& req : queue.requests) {
        if (req.txn_id == requester) {
            // Only earlier ungranted waiters block new requests (FIFO fairness).
            if (!requester_is_holder) {
                break;
            }
            continue;
        }
        if (req.granted && !is_compatible(req.mode, mode)) {
            return false;
        }
        // Prevent writer starvation: a new request cannot jump ahead of an
        // incompatible queued waiter (upgrades are exempt to avoid upgrade deadlock).
        if (!requester_is_holder && !req.granted && !is_compatible(req.mode, mode)) {
            return false;
        }
    }
    return true;
}

std::optional<TxnID> LockManager::detect_deadlock_victim_locked(TxnID start_txn) const
{
    // DFS from start_txn in waits_for_ to check if start_txn is part of a cycle.
    std::unordered_set<TxnID> visited;
    std::vector<TxnID> path;

    auto dfs = [&](auto& self, TxnID u) -> std::optional<TxnID> {
        visited.insert(u);
        path.push_back(u);

        auto it = waits_for_.find(u);
        if (it != waits_for_.end()) {
            for (TxnID v : it->second) {
                if (v == start_txn) {
                    // Cycle found: pick youngest TxnID (largest TxnID) in path as victim.
                    TxnID victim = start_txn;
                    for (TxnID node : path) {
                        if (node > victim) {
                            victim = node;
                        }
                    }
                    return victim;
                }
                if (visited.find(v) == visited.end()) {
                    if (auto res = self(self, v)) {
                        return res;
                    }
                }
            }
        }
        path.pop_back();
        return std::nullopt;
    };

    return dfs(dfs, start_txn);
}

Result<void> LockManager::lock(TxnID txn_id, const LockResource& resource, LockMode mode,
                               std::chrono::milliseconds timeout)
{
    if (txn_id == INVALID_TXN_ID) {
        return make_error(ErrorCode::InvalidArgument, "Invalid TxnID for lock()");
    }

    std::unique_lock lk(mutex_);
    if (deadlock_victims_.erase(txn_id) > 0) {
        return make_error(ErrorCode::Deadlock, "Transaction was chosen as deadlock victim");
    }

    LockRequestQueue& queue = get_or_create_queue_locked(resource);

    // Check if this transaction already holds a lock on the resource.
    auto existing_it = std::find_if(queue.requests.begin(), queue.requests.end(),
                                    [txn_id](const LockRequest& r) { return r.txn_id == txn_id; });

    if (existing_it != queue.requests.end() && existing_it->granted) {
        if (is_stronger_or_equal(existing_it->mode, mode)) {
            return {};
        }

        // Lock upgrade path.
        if (queue.upgrading) {
            return make_error(ErrorCode::Deadlock,
                              "Concurrent lock upgrade conflict on same resource");
        }
        const LockMode target_mode = combine_modes(existing_it->mode, mode);
        queue.upgrading = true;

        auto update_wait_edges = [&]() {
            auto& edges = waits_for_[txn_id];
            edges.clear();
            for (const auto& req : queue.requests) {
                if (req.txn_id != txn_id && req.granted && !is_compatible(req.mode, target_mode)) {
                    edges.insert(req.txn_id);
                }
            }
        };

        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!can_grant_locked(queue, target_mode, txn_id)) {
            update_wait_edges();
            if (auto victim = detect_deadlock_victim_locked(txn_id)) {
                if (*victim == txn_id) {
                    waits_for_.erase(txn_id);
                    queue.upgrading = false;
                    queue.cv.notify_all();
                    return make_error(ErrorCode::Deadlock, "Deadlock detected during lock upgrade");
                }
                deadlock_victims_.insert(*victim);
                // Wake everyone so the victim sees deadlock_victims_ and aborts.
                for (auto& bucket : buckets_) {
                    for (auto& entry : bucket) {
                        entry.queue->cv.notify_all();
                    }
                }
            }
            if (deadlock_victims_.erase(txn_id) > 0) {
                waits_for_.erase(txn_id);
                queue.upgrading = false;
                queue.cv.notify_all();
                return make_error(ErrorCode::Deadlock, "Transaction aborted as deadlock victim");
            }
            if (queue.cv.wait_until(lk, deadline) == std::cv_status::timeout) {
                if (!can_grant_locked(queue, target_mode, txn_id)) {
                    waits_for_.erase(txn_id);
                    queue.upgrading = false;
                    queue.cv.notify_all();
                    return make_error(ErrorCode::Deadlock, "Lock upgrade timed out");
                }
            }
        }

        waits_for_.erase(txn_id);
        existing_it->mode = target_mode;
        queue.upgrading = false;
        queue.cv.notify_all();
        return {};
    }

    // Fresh lock request.
    queue.requests.push_back(LockRequest{txn_id, mode, false});
    auto req_it = std::prev(queue.requests.end());

    auto update_wait_edges = [&]() {
        auto& edges = waits_for_[txn_id];
        edges.clear();
        for (const auto& req : queue.requests) {
            if (req.txn_id != txn_id && req.granted && !is_compatible(req.mode, mode)) {
                edges.insert(req.txn_id);
            }
        }
    };

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!can_grant_locked(queue, mode, txn_id)) {
        update_wait_edges();
        if (auto victim = detect_deadlock_victim_locked(txn_id)) {
            if (*victim == txn_id) {
                waits_for_.erase(txn_id);
                queue.requests.erase(req_it);
                erase_queue_if_empty_locked(resource);
                return make_error(ErrorCode::Deadlock, "Deadlock detected acquiring lock");
            }
            deadlock_victims_.insert(*victim);
            for (auto& bucket : buckets_) {
                for (auto& entry : bucket) {
                    entry.queue->cv.notify_all();
                }
            }
        }
        if (deadlock_victims_.erase(txn_id) > 0) {
            waits_for_.erase(txn_id);
            queue.requests.erase(req_it);
            erase_queue_if_empty_locked(resource);
            return make_error(ErrorCode::Deadlock, "Transaction aborted as deadlock victim");
        }
        if (queue.cv.wait_until(lk, deadline) == std::cv_status::timeout) {
            if (!can_grant_locked(queue, mode, txn_id)) {
                waits_for_.erase(txn_id);
                queue.requests.erase(req_it);
                erase_queue_if_empty_locked(resource);
                return make_error(ErrorCode::Deadlock, "Lock acquisition timed out");
            }
        }
    }

    waits_for_.erase(txn_id);
    req_it->granted = true;
    txn_locks_[txn_id].push_back(resource);
    return {};
}

Result<void> LockManager::unlock(TxnID txn_id, const LockResource& resource)
{
    std::lock_guard lk(mutex_);
    LockRequestQueue* queue = find_queue_locked(resource);
    if (queue == nullptr) {
        return make_error(ErrorCode::KeyNotFound, "Lock resource not found");
    }

    auto it = std::find_if(queue->requests.begin(), queue->requests.end(),
                           [txn_id](const LockRequest& r) { return r.txn_id == txn_id; });
    if (it == queue->requests.end()) {
        return make_error(ErrorCode::KeyNotFound, "Transaction does not hold lock on resource");
    }

    queue->requests.erase(it);
    queue->cv.notify_all();
    erase_queue_if_empty_locked(resource);

    if (auto t_it = txn_locks_.find(txn_id); t_it != txn_locks_.end()) {
        auto& vec = t_it->second;
        vec.erase(std::remove(vec.begin(), vec.end(), resource), vec.end());
        if (vec.empty()) {
            txn_locks_.erase(t_it);
        }
    }
    return {};
}

void LockManager::unlock_all(TxnID txn_id)
{
    std::lock_guard lk(mutex_);
    waits_for_.erase(txn_id);
    deadlock_victims_.erase(txn_id);

    auto t_it = txn_locks_.find(txn_id);
    if (t_it == txn_locks_.end()) {
        return;
    }

    std::vector<LockResource> held = std::move(t_it->second);
    txn_locks_.erase(t_it);

    for (const auto& res : held) {
        LockRequestQueue* queue = find_queue_locked(res);
        if (queue == nullptr) {
            continue;
        }
        queue->requests.remove_if(
            [txn_id](const LockRequest& r) { return r.txn_id == txn_id; });
        queue->cv.notify_all();
        erase_queue_if_empty_locked(res);
    }
}

bool LockManager::holds_lock(TxnID txn_id, const LockResource& resource, LockMode min_mode) const
{
    std::lock_guard lk(mutex_);
    const LockRequestQueue* queue = find_queue_locked(resource);
    if (queue == nullptr) {
        return false;
    }
    for (const auto& req : queue->requests) {
        if (req.txn_id == txn_id && req.granted && is_stronger_or_equal(req.mode, min_mode)) {
            return true;
        }
    }
    return false;
}

std::size_t LockManager::bucket_count() const
{
    std::lock_guard lk(mutex_);
    return buckets_.size();
}

std::size_t LockManager::resource_count() const
{
    std::lock_guard lk(mutex_);
    return num_entries_;
}

std::vector<std::pair<TxnID, TxnID>> LockManager::wait_for_edges() const
{
    std::lock_guard lk(mutex_);
    std::vector<std::pair<TxnID, TxnID>> edges;
    for (const auto& [waiter, holders] : waits_for_) {
        for (TxnID holder : holders) {
            edges.emplace_back(waiter, holder);
        }
    }
    return edges;
}

} // namespace tinydb::transaction
