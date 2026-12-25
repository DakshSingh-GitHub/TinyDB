#include "tinydb/transaction/mvcc.hpp"

#include <algorithm>
#include <cstring>

namespace tinydb::transaction {

namespace {

void write_u16_le(std::byte* out, uint16_t v) noexcept
{
    out[0] = static_cast<std::byte>(v & 0xFFU);
    out[1] = static_cast<std::byte>((v >> 8U) & 0xFFU);
}

void write_u32_le(std::byte* out, uint32_t v) noexcept
{
    for (std::size_t i = 0; i < 4; ++i) {
        out[i] = static_cast<std::byte>((v >> (i * 8U)) & 0xFFU);
    }
}

void write_u64_le(std::byte* out, uint64_t v) noexcept
{
    for (std::size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<std::byte>((v >> (i * 8U)) & 0xFFU);
    }
}

uint16_t read_u16_le(const std::byte* in) noexcept
{
    return static_cast<uint16_t>(std::to_integer<uint8_t>(in[0])) |
           static_cast<uint16_t>(std::to_integer<uint8_t>(in[1]) << 8U);
}

uint32_t read_u32_le(const std::byte* in) noexcept
{
    uint32_t v = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        v |= static_cast<uint32_t>(std::to_integer<uint8_t>(in[i])) << (i * 8U);
    }
    return v;
}

uint64_t read_u64_le(const std::byte* in) noexcept
{
    uint64_t v = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(std::to_integer<uint8_t>(in[i])) << (i * 8U);
    }
    return v;
}

} // namespace

MvccManager::~MvccManager()
{
    stop_vacuum_worker();
}

std::vector<std::byte> MvccManager::encode_tuple(const MvccHeader& hdr,
                                                 std::span<const std::byte> payload)
{
    std::vector<std::byte> out(MvccHeader::SIZE + payload.size());
    write_header_in_place(std::span<std::byte>(out.data(), MvccHeader::SIZE), hdr);
    if (!payload.empty()) {
        std::memcpy(out.data() + MvccHeader::SIZE, payload.data(), payload.size());
    }
    return out;
}

bool MvccManager::has_mvcc_header(std::span<const std::byte> raw) noexcept
{
    if (raw.size() < MvccHeader::SIZE) {
        return false;
    }
    return read_u32_le(raw.data()) == MvccHeader::MAGIC;
}

MvccHeader MvccManager::decode_header(std::span<const std::byte> raw) noexcept
{
    if (!has_mvcc_header(raw)) {
        // Legacy / pre-MVCC tuple: treat as committed at txn 0.
        return MvccHeader{0, INVALID_TXN_ID, RID{}, MvccHeader::FLAG_XMIN_COMMITTED};
    }
    MvccHeader hdr{};
    hdr.xmin = read_u64_le(raw.data() + 4);
    hdr.xmax = read_u64_le(raw.data() + 12);
    hdr.prev_version_rid.page_id = read_u32_le(raw.data() + 20);
    hdr.prev_version_rid.slot_id = read_u16_le(raw.data() + 24);
    hdr.flags = read_u16_le(raw.data() + 26);
    return hdr;
}

std::span<const std::byte> MvccManager::decode_payload(std::span<const std::byte> raw) noexcept
{
    if (!has_mvcc_header(raw)) {
        return raw;
    }
    return raw.subspan(MvccHeader::SIZE);
}

void MvccManager::write_header_in_place(std::span<std::byte> raw, const MvccHeader& hdr) noexcept
{
    if (raw.size() < MvccHeader::SIZE) {
        return;
    }
    write_u32_le(raw.data(), MvccHeader::MAGIC);
    write_u64_le(raw.data() + 4, hdr.xmin);
    write_u64_le(raw.data() + 12, hdr.xmax);
    write_u32_le(raw.data() + 20, hdr.prev_version_rid.page_id);
    write_u16_le(raw.data() + 24, hdr.prev_version_rid.slot_id);
    write_u16_le(raw.data() + 26, hdr.flags);
}

void MvccManager::register_txn(TxnID txn_id, IsolationLevel iso)
{
    std::lock_guard lock(mutex_);
    TxnMeta meta{};
    meta.status = CommitStatus::ACTIVE;
    meta.isolation = iso;
    txns_[txn_id] = meta;
    if (iso == IsolationLevel::SERIALIZABLE) {
        ++active_serializable_count_;
    }
}

void MvccManager::update_isolation(TxnID txn_id, IsolationLevel iso)
{
    std::lock_guard lock(mutex_);
    auto it = txns_.find(txn_id);
    if (it == txns_.end() || it->second.isolation == iso) {
        return;
    }
    const bool is_live = (it->second.status == CommitStatus::ACTIVE ||
                          it->second.status == CommitStatus::PREPARED);
    if (is_live) {
        if (it->second.isolation == IsolationLevel::SERIALIZABLE &&
            iso != IsolationLevel::SERIALIZABLE && active_serializable_count_ > 0) {
            --active_serializable_count_;
        } else if (it->second.isolation != IsolationLevel::SERIALIZABLE &&
                   iso == IsolationLevel::SERIALIZABLE) {
            ++active_serializable_count_;
        }
    }
    it->second.isolation = iso;
    cleanup_siread_if_idle_locked();
}

void MvccManager::mark_prepared(TxnID txn_id)
{
    std::lock_guard lock(mutex_);
    if (auto it = txns_.find(txn_id); it != txns_.end()) {
        it->second.status = CommitStatus::PREPARED;
    }
}

Result<void> MvccManager::check_ssi_commit(TxnID txn_id) const
{
    std::lock_guard lock(mutex_);
    auto it = txns_.find(txn_id);
    if (it != txns_.end() &&
        it->second.isolation == IsolationLevel::SERIALIZABLE &&
        it->second.in_conflict && it->second.out_conflict) {
        return make_error(ErrorCode::SerializationFailure,
                          "SSI dangerous rw-antidependency structure detected on commit");
    }
    return {};
}

Result<void> MvccManager::mark_committed(TxnID txn_id)
{
    std::lock_guard lock(mutex_);
    auto it = txns_.find(txn_id);
    if (it != txns_.end()) {
        if (it->second.isolation == IsolationLevel::SERIALIZABLE &&
            it->second.in_conflict && it->second.out_conflict) {
            it->second.status = CommitStatus::ABORTED;
            if (active_serializable_count_ > 0) {
                --active_serializable_count_;
            }
            cleanup_siread_if_idle_locked();
            return make_error(ErrorCode::SerializationFailure,
                              "SSI dangerous rw-antidependency structure detected on commit");
        }
        it->second.status = CommitStatus::COMMITTED;
        it->second.commit_ts = commit_clock_.fetch_add(1, std::memory_order_acq_rel);
        if (it->second.isolation == IsolationLevel::SERIALIZABLE &&
            active_serializable_count_ > 0) {
            --active_serializable_count_;
        }
        cleanup_siread_if_idle_locked();
    }
    return {};
}

void MvccManager::mark_aborted(TxnID txn_id)
{
    std::lock_guard lock(mutex_);
    auto it = txns_.find(txn_id);
    if (it != txns_.end()) {
        const bool was_ser = (it->second.isolation == IsolationLevel::SERIALIZABLE) &&
                             (it->second.status == CommitStatus::ACTIVE ||
                              it->second.status == CommitStatus::PREPARED);
        it->second.status = CommitStatus::ABORTED;
        if (was_ser && active_serializable_count_ > 0) {
            --active_serializable_count_;
        }
        cleanup_siread_if_idle_locked();
    }
}

CommitStatus MvccManager::get_status(TxnID txn_id) const
{
    if (txn_id == 0) {
        return CommitStatus::COMMITTED;
    }
    std::lock_guard lock(mutex_);
    if (auto it = txns_.find(txn_id); it != txns_.end()) {
        return it->second.status;
    }
    // Transactions not in the in-memory table (e.g., from before reopen/recovery) are committed.
    return CommitStatus::COMMITTED;
}

uint64_t MvccManager::get_commit_ts(TxnID txn_id) const
{
    std::lock_guard lock(mutex_);
    if (auto it = txns_.find(txn_id); it != txns_.end()) {
        return it->second.commit_ts;
    }
    return 0;
}

Snapshot MvccManager::take_snapshot(TxnID owner_txn_id, TxnID next_txn_id) const
{
    std::lock_guard lock(mutex_);
    Snapshot snap{};
    snap.xmax = next_txn_id;
    snap.xmin = next_txn_id;
    snap.snapshot_ts = commit_clock_.load(std::memory_order_acquire);
    snap.owner_txn_id = owner_txn_id;

    for (const auto& [tid, meta] : txns_) {
        if (meta.status == CommitStatus::ACTIVE || meta.status == CommitStatus::PREPARED) {
            snap.active_txns.push_back(tid);
            if (tid < snap.xmin) {
                snap.xmin = tid;
            }
        }
    }
    std::sort(snap.active_txns.begin(), snap.active_txns.end());
    return snap;
}

bool MvccManager::is_txn_visible_to_snapshot_locked(TxnID tid, const Snapshot& snap) const
{
    if (tid == 0) {
        return true;
    }
    if (tid == snap.owner_txn_id) {
        return true;
    }
    if (tid >= snap.xmax) {
        return false;
    }
    if (std::binary_search(snap.active_txns.begin(), snap.active_txns.end(), tid)) {
        return false;
    }

    auto it = txns_.find(tid);
    if (it == txns_.end()) {
        // Historical committed transaction from a prior session.
        return true;
    }
    return it->second.status == CommitStatus::COMMITTED;
}

bool MvccManager::is_visible(const MvccHeader& hdr, const Snapshot& snap) const
{
    std::lock_guard lock(mutex_);
    if (!is_txn_visible_to_snapshot_locked(hdr.xmin, snap)) {
        return false;
    }
    if (hdr.xmax == INVALID_TXN_ID) {
        return true;
    }
    if (hdr.xmax == snap.owner_txn_id) {
        return false;
    }
    // If xmax is visible (committed before our snapshot), the tuple was deleted before us.
    return !is_txn_visible_to_snapshot_locked(hdr.xmax, snap);
}

bool MvccManager::is_dead(const MvccHeader& hdr, TxnID oldest_active) const
{
    std::lock_guard lock(mutex_);
    // Case 1: Creating transaction aborted -> dead immediately.
    if (hdr.xmin != 0) {
        if (auto it = txns_.find(hdr.xmin); it != txns_.end()) {
            if (it->second.status == CommitStatus::ABORTED) {
                return true;
            }
            if (it->second.status != CommitStatus::COMMITTED) {
                return false;
            }
        }
    }
    // Case 2: Deleted/updated by a committed transaction older than oldest_active_xmin.
    if (hdr.xmax != INVALID_TXN_ID) {
        auto it = txns_.find(hdr.xmax);
        const bool xmax_committed =
            (it == txns_.end()) || (it->second.status == CommitStatus::COMMITTED);
        if (xmax_committed && hdr.xmax < oldest_active) {
            return true;
        }
    }
    return false;
}

TxnID MvccManager::oldest_active_xmin(TxnID fallback_next_txn_id) const
{
    std::lock_guard lock(mutex_);
    TxnID oldest = fallback_next_txn_id;
    for (const auto& [tid, meta] : txns_) {
        if ((meta.status == CommitStatus::ACTIVE || meta.status == CommitStatus::PREPARED) &&
            tid < oldest) {
            oldest = tid;
        }
    }
    return oldest;
}

void MvccManager::prune_history(TxnID oldest_active)
{
    std::lock_guard lock(mutex_);
    if (active_serializable_count_ > 0) {
        return;
    }
    for (auto it = txns_.begin(); it != txns_.end();) {
        if (it->first < oldest_active &&
            it->second.status == CommitStatus::COMMITTED) {
            it = txns_.erase(it);
        } else {
            ++it;
        }
    }
}

Result<void> MvccManager::check_write_conflict(const MvccHeader& hdr, const Snapshot& snap,
                                               IsolationLevel iso, TxnID writer_txn_id)
{
    std::lock_guard lock(mutex_);

    // Check if the head version itself was created/updated in place by another
    // transaction after our snapshot (lost-update / first-committer-wins check).
    if (iso != IsolationLevel::READ_COMMITTED &&
        hdr.xmin != 0 && hdr.xmin != INVALID_TXN_ID && hdr.xmin != writer_txn_id) {
        auto xmin_it = txns_.find(hdr.xmin);
        if (xmin_it != txns_.end()) {
            if (xmin_it->second.status == CommitStatus::ACTIVE ||
                xmin_it->second.status == CommitStatus::PREPARED) {
                return make_error(ErrorCode::SerializationFailure,
                                  "Write-write conflict: tuple modified by active transaction");
            }
            if (xmin_it->second.status == CommitStatus::COMMITTED &&
                !is_txn_visible_to_snapshot_locked(hdr.xmin, snap)) {
                return make_error(ErrorCode::SerializationFailure,
                                  "Concurrent update conflict under snapshot isolation");
            }
        } else if (!is_txn_visible_to_snapshot_locked(hdr.xmin, snap)) {
            return make_error(ErrorCode::SerializationFailure,
                              "Concurrent update conflict under snapshot isolation");
        }
    }

    if (hdr.xmax == INVALID_TXN_ID || hdr.xmax == writer_txn_id) {
        return {};
    }

    auto it = txns_.find(hdr.xmax);
    if (it == txns_.end()) {
        // Historical committed delete.
        if (iso != IsolationLevel::READ_COMMITTED) {
            return make_error(ErrorCode::SerializationFailure,
                              "Concurrent update/delete conflict (first-committer-wins)");
        }
        return {};
    }

    if (it->second.status == CommitStatus::ABORTED) {
        return {};
    }
    if (it->second.status == CommitStatus::ACTIVE || it->second.status == CommitStatus::PREPARED) {
        return make_error(ErrorCode::SerializationFailure,
                          "Write-write conflict: tuple locked by active transaction");
    }
    // Committed: if not visible to our snapshot, it committed concurrently after our snapshot.
    if (iso != IsolationLevel::READ_COMMITTED &&
        !is_txn_visible_to_snapshot_locked(hdr.xmax, snap)) {
        return make_error(ErrorCode::SerializationFailure,
                          "Concurrent update/delete conflict under snapshot isolation");
    }
    return {};
}

void MvccManager::record_siread_tuple(TxnID reader_txn_id, RID rid)
{
    std::lock_guard lock(mutex_);
    auto it = txns_.find(reader_txn_id);
    if (it == txns_.end() || it->second.isolation != IsolationLevel::SERIALIZABLE) {
        return;
    }
    auto& vec = siread_tuples_[rid];
    if (std::find(vec.begin(), vec.end(), reader_txn_id) == vec.end()) {
        vec.push_back(reader_txn_id);
    }
}

void MvccManager::record_siread_table(TxnID reader_txn_id, uint64_t table_oid)
{
    std::lock_guard lock(mutex_);
    auto it = txns_.find(reader_txn_id);
    if (it == txns_.end() || it->second.isolation != IsolationLevel::SERIALIZABLE) {
        return;
    }
    auto& vec = siread_tables_[table_oid];
    if (std::find(vec.begin(), vec.end(), reader_txn_id) == vec.end()) {
        vec.push_back(reader_txn_id);
    }
}

Result<void> MvccManager::on_tuple_write(TxnID writer_txn_id, const Snapshot& writer_snap,
                                         uint64_t table_oid, RID rid, bool is_insert)
{
    std::lock_guard lock(mutex_);
    auto w_it = txns_.find(writer_txn_id);

    auto mark_rw = [&](TxnID reader_id) -> bool {
        if (reader_id == writer_txn_id) {
            return false;
        }
        auto r_it = txns_.find(reader_id);
        if (r_it == txns_.end() || r_it->second.status == CommitStatus::ABORTED) {
            return false;
        }
        // Skip non-concurrent readers that committed before our snapshot.
        if (r_it->second.status == CommitStatus::COMMITTED &&
            writer_snap.xmax != 0 &&
            is_txn_visible_to_snapshot_locked(reader_id, writer_snap)) {
            return false;
        }
        r_it->second.out_conflict = true;
        if (w_it != txns_.end()) {
            w_it->second.in_conflict = true;
            if (w_it->second.isolation == IsolationLevel::SERIALIZABLE &&
                w_it->second.in_conflict && w_it->second.out_conflict) {
                return true;
            }
        }
        // Dangerous structure T0 -rw-> T1(committed) -rw-> writer: T1 already
        // committed, so writer must abort to prevent write-skew.
        if (r_it->second.isolation == IsolationLevel::SERIALIZABLE &&
            r_it->second.status == CommitStatus::COMMITTED &&
            r_it->second.in_conflict && r_it->second.out_conflict) {
            return true;
        }
        return false;
    };

    if (!is_insert) {
        if (auto sit = siread_tuples_.find(rid); sit != siread_tuples_.end()) {
            for (TxnID reader_id : sit->second) {
                if (mark_rw(reader_id)) {
                    return make_error(ErrorCode::SerializationFailure,
                                      "SSI rw-antidependency cycle detected on write");
                }
            }
        }
    }
    if (auto sit = siread_tables_.find(table_oid); sit != siread_tables_.end()) {
        for (TxnID reader_id : sit->second) {
            if (mark_rw(reader_id)) {
                return make_error(ErrorCode::SerializationFailure,
                                  "SSI predicate rw-antidependency cycle detected");
            }
        }
    }
    return {};
}

void MvccManager::on_read_newer_version(TxnID reader_txn_id, TxnID writer_txn_id)
{
    if (reader_txn_id == writer_txn_id || writer_txn_id == INVALID_TXN_ID || writer_txn_id == 0) {
        return;
    }
    std::lock_guard lock(mutex_);
    auto r_it = txns_.find(reader_txn_id);
    auto w_it = txns_.find(writer_txn_id);
    if (r_it == txns_.end() || r_it->second.isolation != IsolationLevel::SERIALIZABLE) {
        return;
    }
    if (w_it != txns_.end() && w_it->second.status != CommitStatus::ABORTED) {
        r_it->second.out_conflict = true;
        w_it->second.in_conflict = true;
    }
}

void MvccManager::cleanup_siread_if_idle_locked()
{
    if (active_serializable_count_ == 0) {
        siread_tuples_.clear();
        siread_tables_.clear();
    }
}

void MvccManager::start_vacuum_worker(std::function<void()> vacuum_fn,
                                      std::chrono::milliseconds interval)
{
    stop_vacuum_worker();
    {
        std::lock_guard lock(vacuum_mutex_);
        vacuum_stop_ = false;
    }
    vacuum_thread_ = std::thread([this, fn = std::move(vacuum_fn), interval]() {
        std::unique_lock lock(vacuum_mutex_);
        while (!vacuum_stop_) {
            if (vacuum_cv_.wait_for(lock, interval, [this] { return vacuum_stop_; })) {
                break;
            }
            lock.unlock();
            if (fn) {
                fn();
            }
            lock.lock();
        }
    });
}

void MvccManager::stop_vacuum_worker()
{
    {
        std::lock_guard lock(vacuum_mutex_);
        vacuum_stop_ = true;
    }
    vacuum_cv_.notify_all();
    if (vacuum_thread_.joinable()) {
        vacuum_thread_.join();
    }
}

} // namespace tinydb::transaction
