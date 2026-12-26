#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"

namespace tinydb::transaction {

enum class IsolationLevel : uint8_t {
    READ_COMMITTED = 0,
    REPEATABLE_READ = 1,
    SERIALIZABLE = 2,
};

enum class CommitStatus : uint8_t {
    ACTIVE = 0,
    COMMITTED = 1,
    ABORTED = 2,
    PREPARED = 3,
};

struct MvccHeader {
    static constexpr uint32_t MAGIC = 0x4D564331U; // "MVC1"
    static constexpr std::size_t SIZE = 28;
    static constexpr uint16_t FLAG_NONE = 0x0000;
    static constexpr uint16_t FLAG_XMIN_COMMITTED = 0x0001;
    static constexpr uint16_t FLAG_XMAX_COMMITTED = 0x0002;
    static constexpr uint16_t FLAG_OVERFLOW = 0x0004;

    TxnID xmin{0};
    TxnID xmax{INVALID_TXN_ID};
    RID prev_version_rid{};
    uint16_t flags{FLAG_NONE};
};

struct Snapshot {
    TxnID xmin{1};
    TxnID xmax{1};
    std::vector<TxnID> active_txns;
    uint64_t snapshot_ts{0};
    TxnID owner_txn_id{INVALID_TXN_ID};
};

struct RIDHash {
    std::size_t operator()(const RID& r) const noexcept
    {
        return (static_cast<std::size_t>(r.page_id) << 16) ^ static_cast<std::size_t>(r.slot_id);
    }
};

// Manages MVCC transaction commit log, snapshots, version header encoding,
// Serializable Snapshot Isolation (SSI) rw-antidependency tracking, and vacuuming.
class MvccManager {
public:
    MvccManager() = default;
    ~MvccManager();

    MvccManager(const MvccManager&) = delete;
    MvccManager& operator=(const MvccManager&) = delete;

    // Tuple header encoding/decoding
    [[nodiscard]] static std::vector<std::byte> encode_tuple(
        const MvccHeader& hdr, std::span<const std::byte> payload);
    [[nodiscard]] static bool has_mvcc_header(std::span<const std::byte> raw) noexcept;
    [[nodiscard]] static MvccHeader decode_header(std::span<const std::byte> raw) noexcept;
    [[nodiscard]] static std::span<const std::byte> decode_payload(
        std::span<const std::byte> raw) noexcept;
    static void write_header_in_place(std::span<std::byte> raw, const MvccHeader& hdr) noexcept;

    // Transaction lifecycle tracking
    void register_txn(TxnID txn_id, IsolationLevel iso = IsolationLevel::READ_COMMITTED);
    void update_isolation(TxnID txn_id, IsolationLevel iso);
    void mark_prepared(TxnID txn_id);
    [[nodiscard]] Result<void> check_ssi_commit(TxnID txn_id) const;
    [[nodiscard]] Result<void> mark_committed(TxnID txn_id);
    void mark_aborted(TxnID txn_id);

    [[nodiscard]] CommitStatus get_status(TxnID txn_id) const;
    [[nodiscard]] uint64_t get_commit_ts(TxnID txn_id) const;

    // Snapshots & visibility
    [[nodiscard]] Snapshot take_snapshot(TxnID owner_txn_id, TxnID next_txn_id) const;
    [[nodiscard]] bool is_visible(const MvccHeader& hdr, const Snapshot& snap) const;
    [[nodiscard]] bool is_dead(const MvccHeader& hdr, TxnID oldest_active_xmin) const;
    [[nodiscard]] TxnID oldest_active_xmin(TxnID fallback_next_txn_id) const;
    void prune_history(TxnID oldest_active_xmin);

    // Write-write conflict check for UPDATE / DELETE
    [[nodiscard]] Result<void> check_write_conflict(const MvccHeader& hdr, const Snapshot& snap,
                                                    IsolationLevel iso, TxnID writer_txn_id);

    // Serializable Snapshot Isolation (SSI): SIREAD locks and rw-antidependency detection
    void record_siread_tuple(TxnID reader_txn_id, RID rid);
    void record_siread_table(TxnID reader_txn_id, uint64_t table_oid);
    [[nodiscard]] Result<void> on_tuple_write(TxnID writer_txn_id, const Snapshot& writer_snap,
                                              uint64_t table_oid, RID rid, bool is_insert);
    void on_read_newer_version(TxnID reader_txn_id, TxnID writer_txn_id);

    // Background vacuum worker management
    void start_vacuum_worker(std::function<void()> vacuum_fn,
                             std::chrono::milliseconds interval = std::chrono::milliseconds(500));
    void stop_vacuum_worker();

private:
    struct TxnMeta {
        CommitStatus status{CommitStatus::ACTIVE};
        IsolationLevel isolation{IsolationLevel::READ_COMMITTED};
        uint64_t commit_ts{0};
        bool in_conflict{false};
        bool out_conflict{false};
    };

    [[nodiscard]] bool is_txn_visible_to_snapshot_locked(TxnID tid, const Snapshot& snap) const;
    void cleanup_siread_if_idle_locked();

    mutable std::mutex mutex_;
    std::unordered_map<TxnID, TxnMeta> txns_;
    std::atomic<uint64_t> commit_clock_{1};

    // SSI tracking
    std::unordered_map<RID, std::vector<TxnID>, RIDHash> siread_tuples_;
    std::unordered_map<uint64_t, std::vector<TxnID>> siread_tables_;
    std::size_t active_serializable_count_{0};

    // Background vacuum worker
    std::mutex vacuum_mutex_;
    std::condition_variable vacuum_cv_;
    bool vacuum_stop_{false};
    std::thread vacuum_thread_;
};

} // namespace tinydb::transaction
