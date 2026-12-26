#include "tinydb/transaction/transaction_manager.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <queue>
#include <utility>

#include "tinydb/index/bplus_tree.hpp"
#include "tinydb/storage/slotted_page.hpp"

namespace tinydb::transaction {

namespace {

std::array<std::byte, 6> encode_rid(RID rid)
{
    std::array<std::byte, 6> bytes{};
    for (std::size_t i = 0; i < 4; ++i) {
        bytes[i] = static_cast<std::byte>((rid.page_id >> (i * 8U)) & 0xFFU);
    }
    bytes[4] = static_cast<std::byte>(rid.slot_id & 0xFFU);
    bytes[5] = static_cast<std::byte>((rid.slot_id >> 8U) & 0xFFU);
    return bytes;
}

Result<RID> decode_rid(std::span<const std::byte> bytes)
{
    if (bytes.size() != 6) {
        return make_error(ErrorCode::CorruptPage, "Invalid forwarded RID image size");
    }
    PageID pid = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        pid |= static_cast<PageID>(std::to_integer<uint8_t>(bytes[i])) << (i * 8U);
    }
    const auto sid = static_cast<SlotID>(
        static_cast<uint16_t>(std::to_integer<uint8_t>(bytes[4])) |
        (static_cast<uint16_t>(std::to_integer<uint8_t>(bytes[5])) << 8U));
    return RID{pid, sid};
}

} // namespace

TransactionManager::TransactionManager(storage::BufferPool* buffer_pool, WALManager* wal_manager)
    : buffer_pool_(buffer_pool), wal_manager_(wal_manager)
{}

Result<Transaction*> TransactionManager::begin(IsolationLevel iso)
{
    auto txn = std::make_unique<Transaction>();
    txn->state = TxnState::ACTIVE;
    txn->isolation_level = iso;

    TxnID tid = INVALID_TXN_ID;
    {
        std::lock_guard lock(mutex_);
        tid = next_txn_id_.fetch_add(1, std::memory_order_acq_rel);
        txn->txn_id = tid;
        mvcc_manager_.register_txn(tid, iso);
        txn->snapshot = mvcc_manager_.take_snapshot(
            tid, next_txn_id_.load(std::memory_order_acquire));
    }

    LogRecord rec{};
    rec.txn_id = tid;
    rec.prev_lsn = INVALID_LSN;
    rec.type = LogRecordType::BEGIN;

    auto lsn = wal_manager_->append_record(rec);
    if (!lsn) {
        mvcc_manager_.mark_aborted(tid);
        return std::unexpected(lsn.error());
    }
    txn->last_lsn = *lsn;

    Transaction* raw = txn.get();
    {
        std::lock_guard lock(mutex_);
        active_txns_[tid] = std::move(txn);
    }
    return raw;
}

Result<LSN> TransactionManager::log_insert(Transaction& txn, PageID page_id, SlotID slot_id,
                                           std::span<const std::byte> after_image)
{
    if (txn.state != TxnState::ACTIVE) {
        return make_error(ErrorCode::TxAborted, "Transaction is not active");
    }

    LogRecord rec{};
    rec.txn_id = txn.txn_id;
    rec.prev_lsn = txn.last_lsn;
    rec.type = LogRecordType::INSERT;
    rec.page_id = page_id;
    rec.slot_id = slot_id;
    rec.after_image.assign(after_image.begin(), after_image.end());

    auto lsn = wal_manager_->append_record(rec);
    if (!lsn) {
        return std::unexpected(lsn.error());
    }

    txn.write_set.push_back(UndoEntry{
        LogRecordType::INSERT,
        *lsn,
        txn.last_lsn,
        page_id,
        slot_id,
        {},
    });
    txn.last_lsn = *lsn;
    return *lsn;
}

Result<LSN> TransactionManager::log_update(Transaction& txn, PageID page_id, SlotID slot_id,
                                           std::span<const std::byte> before_image,
                                           std::span<const std::byte> after_image)
{
    if (txn.state != TxnState::ACTIVE) {
        return make_error(ErrorCode::TxAborted, "Transaction is not active");
    }

    LogRecord rec{};
    rec.txn_id = txn.txn_id;
    rec.prev_lsn = txn.last_lsn;
    rec.type = LogRecordType::UPDATE;
    rec.page_id = page_id;
    rec.slot_id = slot_id;
    rec.before_image.assign(before_image.begin(), before_image.end());
    rec.after_image.assign(after_image.begin(), after_image.end());

    auto lsn = wal_manager_->append_record(rec);
    if (!lsn) {
        return std::unexpected(lsn.error());
    }

    txn.write_set.push_back(UndoEntry{
        LogRecordType::UPDATE,
        *lsn,
        txn.last_lsn,
        page_id,
        slot_id,
        rec.before_image,
    });
    txn.last_lsn = *lsn;
    return *lsn;
}

Result<LSN> TransactionManager::log_delete(Transaction& txn, PageID page_id, SlotID slot_id,
                                           std::span<const std::byte> before_image)
{
    if (txn.state != TxnState::ACTIVE) {
        return make_error(ErrorCode::TxAborted, "Transaction is not active");
    }

    LogRecord rec{};
    rec.txn_id = txn.txn_id;
    rec.prev_lsn = txn.last_lsn;
    rec.type = LogRecordType::DELETE;
    rec.page_id = page_id;
    rec.slot_id = slot_id;
    rec.before_image.assign(before_image.begin(), before_image.end());

    auto lsn = wal_manager_->append_record(rec);
    if (!lsn) {
        return std::unexpected(lsn.error());
    }

    txn.write_set.push_back(UndoEntry{
        LogRecordType::DELETE,
        *lsn,
        txn.last_lsn,
        page_id,
        slot_id,
        rec.before_image,
    });
    txn.last_lsn = *lsn;
    return *lsn;
}

Result<LSN> TransactionManager::log_forward(Transaction& txn, PageID page_id, SlotID slot_id,
                                            std::span<const std::byte> before_image,
                                            RID target_rid)
{
    if (txn.state != TxnState::ACTIVE) {
        return make_error(ErrorCode::TxAborted, "Transaction is not active");
    }

    const auto encoded_rid = encode_rid(target_rid);
    LogRecord rec{};
    rec.txn_id = txn.txn_id;
    rec.prev_lsn = txn.last_lsn;
    rec.type = LogRecordType::FORWARD;
    rec.page_id = page_id;
    rec.slot_id = slot_id;
    rec.before_image.assign(before_image.begin(), before_image.end());
    rec.after_image.assign(encoded_rid.begin(), encoded_rid.end());

    auto lsn = wal_manager_->append_record(rec);
    if (!lsn) {
        return std::unexpected(lsn.error());
    }

    txn.write_set.push_back(UndoEntry{
        LogRecordType::FORWARD,
        *lsn,
        txn.last_lsn,
        page_id,
        slot_id,
        rec.before_image,
    });
    txn.last_lsn = *lsn;
    return *lsn;
}

Result<LSN> TransactionManager::log_page_write(Transaction& txn, PageID page_id,
                                               std::span<const std::byte, PAGE_SIZE> before_image,
                                               std::span<const std::byte, PAGE_SIZE> after_image)
{
    return log_update(txn, page_id, FULL_PAGE_SLOT, before_image, after_image);
}

Result<LSN> TransactionManager::log_btree_insert(Transaction& txn, PageID page_id,
                                                 std::span<const std::byte> entry_bytes)
{
    if (txn.state != TxnState::ACTIVE) {
        return make_error(ErrorCode::TxAborted, "Transaction is not active");
    }

    LogRecord rec{};
    rec.txn_id = txn.txn_id;
    rec.prev_lsn = txn.last_lsn;
    rec.type = LogRecordType::BTREE_INSERT;
    rec.page_id = page_id;
    rec.slot_id = 0;
    rec.after_image.assign(entry_bytes.begin(), entry_bytes.end());

    auto lsn = wal_manager_->append_record(rec);
    if (!lsn) {
        return std::unexpected(lsn.error());
    }

    txn.write_set.push_back(UndoEntry{
        LogRecordType::BTREE_INSERT,
        *lsn,
        txn.last_lsn,
        page_id,
        0,
        rec.after_image,
    });
    txn.last_lsn = *lsn;
    return *lsn;
}

Result<LSN> TransactionManager::log_btree_delete(Transaction& txn, PageID page_id,
                                                 std::span<const std::byte> entry_bytes)
{
    if (txn.state != TxnState::ACTIVE) {
        return make_error(ErrorCode::TxAborted, "Transaction is not active");
    }

    LogRecord rec{};
    rec.txn_id = txn.txn_id;
    rec.prev_lsn = txn.last_lsn;
    rec.type = LogRecordType::BTREE_DELETE;
    rec.page_id = page_id;
    rec.slot_id = 0;
    rec.before_image.assign(entry_bytes.begin(), entry_bytes.end());

    auto lsn = wal_manager_->append_record(rec);
    if (!lsn) {
        return std::unexpected(lsn.error());
    }

    txn.write_set.push_back(UndoEntry{
        LogRecordType::BTREE_DELETE,
        *lsn,
        txn.last_lsn,
        page_id,
        0,
        rec.before_image,
    });
    txn.last_lsn = *lsn;
    return *lsn;
}

Result<void> TransactionManager::commit(Transaction& txn)
{
    if (txn.state != TxnState::ACTIVE) {
        return make_error(ErrorCode::TxAborted, "Cannot commit non-active transaction");
    }

    // Validate SSI before writing WAL COMMIT, without exposing COMMITTED prematurely.
    if (auto ssi_res = mvcc_manager_.check_ssi_commit(txn.txn_id); !ssi_res) {
        (void)abort(txn);
        return ssi_res;
    }

    LogRecord rec{};
    rec.txn_id = txn.txn_id;
    rec.prev_lsn = txn.last_lsn;
    rec.type = LogRecordType::COMMIT;

    auto commit_lsn = wal_manager_->append_record(rec);
    if (!commit_lsn) {
        (void)abort(txn);
        return std::unexpected(commit_lsn.error());
    }
    txn.last_lsn = *commit_lsn;

    // Force WAL up to commit LSN for Durability BEFORE making commit visible in MVCC.
    if (auto res = wal_manager_->flush_to(*commit_lsn); !res) {
        (void)abort(txn);
        return res;
    }

    if (auto ssi_res = mvcc_manager_.mark_committed(txn.txn_id); !ssi_res) {
        (void)abort(txn);
        return ssi_res;
    }

    txn.state = TxnState::COMMITTED;
    const TxnID tid = txn.txn_id;
    std::vector<PageID> freed = std::move(txn.pending_free_pages);
    lock_manager_.unlock_all(tid);
    {
        std::lock_guard lock(mutex_);
        active_txns_.erase(tid);
    }
    if (!freed.empty() && on_free_pages_) {
        on_free_pages_(freed);
    }
    return {};
}

Result<void> TransactionManager::apply_undo_mutation(LogRecordType original_type, PageID page_id,
                                                     SlotID slot_id,
                                                     std::span<const std::byte> before_image,
                                                     LSN clr_lsn)
{
    if (auto res = buffer_pool_->disk_manager()->ensure_page_exists(page_id); !res) {
        return res;
    }
    auto guard = buffer_pool_->fetch_page_write(page_id);
    if (!guard) {
        return std::unexpected(guard.error());
    }

    if (slot_id == FULL_PAGE_SLOT) {
        if (before_image.size() != PAGE_SIZE) {
            return make_error(ErrorCode::CorruptPage, "Invalid full-page undo image size");
        }
        std::memcpy(guard->data().data(), before_image.data(), PAGE_SIZE);
        storage::write_page_lsn(guard->data(), clr_lsn);
        return {};
    }

    if (original_type == LogRecordType::BTREE_INSERT) {
        if (auto res = index::BPlusTree::apply_leaf_delete(guard->data(), before_image); !res) {
            return res;
        }
        storage::write_page_lsn(guard->data(), clr_lsn);
        return {};
    }
    if (original_type == LogRecordType::BTREE_DELETE) {
        if (auto res = index::BPlusTree::apply_leaf_insert(guard->data(), before_image); !res) {
            return res;
        }
        storage::write_page_lsn(guard->data(), clr_lsn);
        return {};
    }

    storage::SlottedPage page(guard->data());
    switch (original_type) {
    case LogRecordType::INSERT: {
        if (!page.is_slot_deleted(slot_id)) {
            if (auto res = page.delete_tuple(slot_id); !res) {
                return res;
            }
        }
        break;
    }
    case LogRecordType::UPDATE:
    case LogRecordType::DELETE:
    case LogRecordType::FORWARD: {
        if (auto res = page.insert_tuple_at(slot_id, before_image); !res) {
            return res;
        }
        break;
    }
    default:
        break;
    }

    page.set_lsn(clr_lsn);
    return {};
}

Result<void> TransactionManager::undo_write_set_range(Transaction& txn, std::size_t target_size)
{
    while (txn.write_set.size() > target_size) {
        const UndoEntry& entry = txn.write_set.back();

        LogRecord clr{};
        clr.txn_id = txn.txn_id;
        clr.prev_lsn = txn.last_lsn;
        clr.type = LogRecordType::CLR;
        clr.undo_next_lsn = entry.prev_lsn;
        clr.page_id = entry.page_id;
        clr.slot_id = entry.slot_id;

        if (entry.slot_id == FULL_PAGE_SLOT) {
            clr.clr_action = ClrAction::UNDO_PAGE_WRITE;
            clr.after_image = entry.before_image;
        } else if (entry.original_type == LogRecordType::INSERT) {
            clr.clr_action = ClrAction::UNDO_INSERT;
        } else if (entry.original_type == LogRecordType::UPDATE) {
            clr.clr_action = ClrAction::UNDO_UPDATE;
            clr.after_image = entry.before_image;
        } else if (entry.original_type == LogRecordType::DELETE) {
            clr.clr_action = ClrAction::UNDO_DELETE;
            clr.after_image = entry.before_image;
        } else if (entry.original_type == LogRecordType::FORWARD) {
            clr.clr_action = ClrAction::UNDO_FORWARD;
            clr.after_image = entry.before_image;
        } else if (entry.original_type == LogRecordType::BTREE_INSERT) {
            clr.clr_action = ClrAction::UNDO_BTREE_INSERT;
            clr.after_image = entry.before_image;
        } else if (entry.original_type == LogRecordType::BTREE_DELETE) {
            clr.clr_action = ClrAction::UNDO_BTREE_DELETE;
            clr.after_image = entry.before_image;
        }

        auto clr_lsn = wal_manager_->append_record(clr);
        if (!clr_lsn) {
            return std::unexpected(clr_lsn.error());
        }
        txn.last_lsn = *clr_lsn;

        if (auto res = apply_undo_mutation(entry.original_type, entry.page_id, entry.slot_id,
                                           entry.before_image, *clr_lsn);
            !res) {
            return res;
        }
        txn.write_set.pop_back();
    }
    return {};
}

Result<void> TransactionManager::abort(Transaction& txn)
{
    if (txn.state != TxnState::ACTIVE && txn.state != TxnState::PREPARED) {
        return make_error(ErrorCode::TxAborted, "Cannot abort non-active transaction");
    }

    if (auto res = undo_write_set_range(txn, 0); !res) {
        return res;
    }

    LogRecord abort_rec{};
    abort_rec.txn_id = txn.txn_id;
    abort_rec.prev_lsn = txn.last_lsn;
    abort_rec.type = LogRecordType::ABORT;

    auto abort_lsn = wal_manager_->append_record(abort_rec);
    if (!abort_lsn) {
        return std::unexpected(abort_lsn.error());
    }
    txn.last_lsn = *abort_lsn;

    if (auto res = wal_manager_->flush_to(*abort_lsn); !res) {
        return res;
    }

    txn.state = TxnState::ABORTED;
    const TxnID tid = txn.txn_id;
    mvcc_manager_.mark_aborted(tid);
    lock_manager_.unlock_all(tid);
    {
        std::lock_guard lock(mutex_);
        active_txns_.erase(tid);
    }
    return {};
}

Result<void> TransactionManager::savepoint(Transaction& txn, std::string_view name)
{
    if (txn.state != TxnState::ACTIVE) {
        return make_error(ErrorCode::TxAborted, "Transaction is not active");
    }
    if (name.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Savepoint name cannot be empty");
    }
    txn.savepoints.push_back(Savepoint{std::string(name), txn.write_set.size(), txn.last_lsn});
    return {};
}

Result<void> TransactionManager::release_savepoint(Transaction& txn, std::string_view name)
{
    if (txn.state != TxnState::ACTIVE) {
        return make_error(ErrorCode::TxAborted, "Transaction is not active");
    }
    for (auto it = txn.savepoints.rbegin(); it != txn.savepoints.rend(); ++it) {
        if (it->name == name) {
            // Release this savepoint and any nested savepoints created after it.
            txn.savepoints.erase(std::next(it).base(), txn.savepoints.end());
            return {};
        }
    }
    return make_error(ErrorCode::KeyNotFound, "Savepoint not found: " + std::string(name));
}

Result<void> TransactionManager::rollback_to_savepoint(Transaction& txn, std::string_view name)
{
    if (txn.state != TxnState::ACTIVE) {
        return make_error(ErrorCode::TxAborted, "Transaction is not active");
    }
    for (auto it = txn.savepoints.rbegin(); it != txn.savepoints.rend(); ++it) {
        if (it->name == name) {
            const std::size_t target_size = it->write_set_size;
            // Discard savepoints created after this one, keeping this savepoint active.
            txn.savepoints.erase(it.base(), txn.savepoints.end());
            return undo_write_set_range(txn, target_size);
        }
    }
    return make_error(ErrorCode::KeyNotFound, "Savepoint not found: " + std::string(name));
}

Result<void> TransactionManager::prepare(Transaction& txn, std::string_view gid)
{
    if (txn.state != TxnState::ACTIVE) {
        return make_error(ErrorCode::TxAborted, "Cannot prepare non-active transaction");
    }
    if (gid.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Prepared transaction GID cannot be empty");
    }

    {
        std::lock_guard lock(mutex_);
        if (prepared_txns_.find(std::string(gid)) != prepared_txns_.end()) {
            return make_error(ErrorCode::DuplicateKey,
                              "Prepared transaction GID already exists: " + std::string(gid));
        }
    }

    LogRecord rec{};
    rec.txn_id = txn.txn_id;
    rec.prev_lsn = txn.last_lsn;
    rec.type = LogRecordType::PREPARE;
    rec.after_image.assign(reinterpret_cast<const std::byte*>(gid.data()),
                           reinterpret_cast<const std::byte*>(gid.data()) + gid.size());

    auto prep_lsn = wal_manager_->append_record(rec);
    if (!prep_lsn) {
        return std::unexpected(prep_lsn.error());
    }
    txn.last_lsn = *prep_lsn;

    if (auto res = wal_manager_->flush_to(*prep_lsn); !res) {
        return res;
    }

    txn.state = TxnState::PREPARED;
    txn.prepared_gid = std::string(gid);
    mvcc_manager_.mark_prepared(txn.txn_id);

    std::lock_guard lock(mutex_);
    auto it = active_txns_.find(txn.txn_id);
    if (it != active_txns_.end()) {
        prepared_txns_[txn.prepared_gid] = std::move(it->second);
        active_txns_.erase(it);
    }
    return {};
}

Result<void> TransactionManager::commit_prepared(std::string_view gid)
{
    std::unique_ptr<Transaction> txn;
    {
        std::lock_guard lock(mutex_);
        auto it = prepared_txns_.find(std::string(gid));
        if (it == prepared_txns_.end()) {
            return make_error(ErrorCode::KeyNotFound,
                              "Prepared transaction not found: " + std::string(gid));
        }
        txn = std::move(it->second);
        prepared_txns_.erase(it);
    }

    if (auto ssi_res = mvcc_manager_.check_ssi_commit(txn->txn_id); !ssi_res) {
        (void)abort(*txn);
        return ssi_res;
    }

    LogRecord rec{};
    rec.txn_id = txn->txn_id;
    rec.prev_lsn = txn->last_lsn;
    rec.type = LogRecordType::COMMIT;

    auto commit_lsn = wal_manager_->append_record(rec);
    if (!commit_lsn) {
        (void)abort(*txn);
        return std::unexpected(commit_lsn.error());
    }
    txn->last_lsn = *commit_lsn;

    if (auto res = wal_manager_->flush_to(*commit_lsn); !res) {
        (void)abort(*txn);
        return res;
    }

    if (auto ssi_res = mvcc_manager_.mark_committed(txn->txn_id); !ssi_res) {
        (void)abort(*txn);
        return ssi_res;
    }

    txn->state = TxnState::COMMITTED;
    std::vector<PageID> freed = std::move(txn->pending_free_pages);
    lock_manager_.unlock_all(txn->txn_id);
    if (!freed.empty() && on_free_pages_) {
        on_free_pages_(freed);
    }
    return {};
}

Result<void> TransactionManager::rollback_prepared(std::string_view gid)
{
    std::unique_ptr<Transaction> txn;
    {
        std::lock_guard lock(mutex_);
        auto it = prepared_txns_.find(std::string(gid));
        if (it == prepared_txns_.end()) {
            return make_error(ErrorCode::KeyNotFound,
                              "Prepared transaction not found: " + std::string(gid));
        }
        txn = std::move(it->second);
        prepared_txns_.erase(it);
    }
    return abort(*txn);
}

Snapshot TransactionManager::refresh_snapshot(Transaction& txn)
{
    if (txn.isolation_level == IsolationLevel::READ_COMMITTED) {
        txn.snapshot = mvcc_manager_.take_snapshot(
            txn.txn_id, next_txn_id_.load(std::memory_order_acquire));
    }
    return txn.snapshot;
}

Snapshot TransactionManager::current_snapshot() const
{
    return mvcc_manager_.take_snapshot(INVALID_TXN_ID,
                                       next_txn_id_.load(std::memory_order_acquire));
}

Result<void> TransactionManager::checkpoint()
{
    if (auto res = wal_manager_->flush_all(); !res) {
        return res;
    }
    if (auto res = buffer_pool_->flush_all(); !res) {
        return res;
    }

    // Only truncate prior WAL records when neither active nor prepared 2PC
    // transactions remain, preserving PREPARE records across checkpoints.
    bool can_truncate = false;
    {
        std::lock_guard lock(mutex_);
        can_truncate = active_txns_.empty() && prepared_txns_.empty();
    }
    if (can_truncate) {
        if (auto res = wal_manager_->truncate(); !res) {
            return res;
        }
    }

    LogRecord cp{};
    const TxnID current_next = next_txn_id_.load(std::memory_order_acquire);
    cp.txn_id = current_next > 1 ? (current_next - 1) : INVALID_TXN_ID;
    cp.prev_lsn = INVALID_LSN;
    cp.type = LogRecordType::CHECKPOINT;

    auto cp_lsn = wal_manager_->append_record(cp);
    if (!cp_lsn) {
        return std::unexpected(cp_lsn.error());
    }
    return wal_manager_->flush_to(*cp_lsn);
}

Result<void> TransactionManager::apply_redo_record(const LogRecord& rec)
{
    if (rec.page_id == INVALID_PAGE_ID) {
        return {};
    }
    if (auto res = buffer_pool_->disk_manager()->ensure_page_exists(rec.page_id); !res) {
        return res;
    }
    auto guard = buffer_pool_->fetch_page_write(rec.page_id);
    if (!guard) {
        return std::unexpected(guard.error());
    }

    if (storage::read_page_lsn(guard->data()) >= rec.lsn) {
        return {};
    }

    if (rec.slot_id == FULL_PAGE_SLOT) {
        if (rec.after_image.size() != PAGE_SIZE) {
            return make_error(ErrorCode::CorruptPage, "Invalid full-page redo image size");
        }
        std::memcpy(guard->data().data(), rec.after_image.data(), PAGE_SIZE);
        storage::write_page_lsn(guard->data(), rec.lsn);
        return {};
    }

    if (rec.type == LogRecordType::BTREE_INSERT ||
        (rec.type == LogRecordType::CLR && rec.clr_action == ClrAction::UNDO_BTREE_DELETE)) {
        if (auto res = index::BPlusTree::apply_leaf_insert(guard->data(), rec.after_image); !res) {
            return res;
        }
        storage::write_page_lsn(guard->data(), rec.lsn);
        return {};
    }
    if (rec.type == LogRecordType::BTREE_DELETE ||
        (rec.type == LogRecordType::CLR && rec.clr_action == ClrAction::UNDO_BTREE_INSERT)) {
        const auto& payload =
            (rec.type == LogRecordType::BTREE_DELETE) ? rec.before_image : rec.after_image;
        if (auto res = index::BPlusTree::apply_leaf_delete(guard->data(), payload); !res) {
            return res;
        }
        storage::write_page_lsn(guard->data(), rec.lsn);
        return {};
    }

    storage::SlottedPage page(guard->data());
    // If replaying onto a newly allocated zeroed page that never reached disk,
    // initialize its slotted-page header so page_id, flags, and links are valid.
    if (page.free_space_offset() == 0 && page.slot_count() == 0 &&
        page.page_id() == 0 && rec.page_id != 0) {
        page.init(rec.page_id, storage::PAGE_FLAG_HEAP);
    }
    switch (rec.type) {
    case LogRecordType::INSERT:
    case LogRecordType::UPDATE:
        if (auto res = page.insert_tuple_at(rec.slot_id, rec.after_image); !res) {
            return res;
        }
        break;
    case LogRecordType::DELETE:
        if (!page.is_slot_deleted(rec.slot_id)) {
            if (auto res = page.delete_tuple(rec.slot_id); !res) {
                return res;
            }
        }
        break;
    case LogRecordType::FORWARD: {
        auto target = decode_rid(rec.after_image);
        if (!target) {
            return std::unexpected(target.error());
        }
        if (auto res = page.mark_forwarded(rec.slot_id, *target); !res) {
            return res;
        }
        break;
    }
    case LogRecordType::CLR:
        switch (rec.clr_action) {
        case ClrAction::UNDO_INSERT:
            if (!page.is_slot_deleted(rec.slot_id)) {
                if (auto res = page.delete_tuple(rec.slot_id); !res) {
                    return res;
                }
            }
            break;
        case ClrAction::UNDO_UPDATE:
        case ClrAction::UNDO_DELETE:
        case ClrAction::UNDO_FORWARD:
            if (auto res = page.insert_tuple_at(rec.slot_id, rec.after_image); !res) {
                return res;
            }
            break;
        case ClrAction::UNDO_PAGE_WRITE:
            if (rec.after_image.size() != PAGE_SIZE) {
                return make_error(ErrorCode::CorruptPage, "Invalid CLR full-page image size");
            }
            std::memcpy(guard->data().data(), rec.after_image.data(), PAGE_SIZE);
            break;
        case ClrAction::UNDO_BTREE_INSERT:
        case ClrAction::UNDO_BTREE_DELETE:
        case ClrAction::NONE:
            break;
        }
        break;
    default:
        break;
    }

    storage::write_page_lsn(guard->data(), rec.lsn);
    return {};
}

Result<RecoveryStats> TransactionManager::recover()
{
    RecoveryStats stats{};
    auto records_res = wal_manager_->read_all_records();
    if (!records_res) {
        return std::unexpected(records_res.error());
    }
    const auto& records = *records_res;
    stats.records_scanned = records.size();

    // ---- Phase 1: Analysis ----
    LSN max_lsn = INVALID_LSN;
    TxnID max_txn_id = INVALID_TXN_ID;
    std::unordered_map<LSN, std::size_t> lsn_to_index;
    lsn_to_index.reserve(records.size());

    std::unordered_map<PageID, LSN> dirty_page_table;
    std::unordered_map<TxnID, LSN> loser_txns;

    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto& rec = records[i];
        lsn_to_index[rec.lsn] = i;
        max_lsn = std::max(max_lsn, rec.lsn);
        max_txn_id = std::max(max_txn_id, rec.txn_id);

        switch (rec.type) {
        case LogRecordType::BEGIN:
            loser_txns[rec.txn_id] = rec.lsn;
            break;
        case LogRecordType::INSERT:
        case LogRecordType::UPDATE:
        case LogRecordType::DELETE:
        case LogRecordType::FORWARD:
        case LogRecordType::BTREE_INSERT:
        case LogRecordType::BTREE_DELETE:
        case LogRecordType::CLR:
            loser_txns[rec.txn_id] = rec.lsn;
            if (rec.page_id != INVALID_PAGE_ID &&
                dirty_page_table.find(rec.page_id) == dirty_page_table.end()) {
                dirty_page_table[rec.page_id] = rec.lsn;
            }
            break;
        case LogRecordType::PREPARE: {
            loser_txns.erase(rec.txn_id);
            std::string gid(reinterpret_cast<const char*>(rec.after_image.data()),
                            rec.after_image.size());
            auto ptxn = std::make_unique<Transaction>();
            ptxn->txn_id = rec.txn_id;
            ptxn->state = TxnState::PREPARED;
            ptxn->last_lsn = rec.lsn;
            ptxn->prepared_gid = gid;
            mvcc_manager_.register_txn(rec.txn_id, IsolationLevel::READ_COMMITTED);
            mvcc_manager_.mark_prepared(rec.txn_id);
            prepared_txns_[std::move(gid)] = std::move(ptxn);
            break;
        }
        case LogRecordType::COMMIT:
            loser_txns.erase(rec.txn_id);
            if (!prepared_txns_.empty()) {
                for (auto pit = prepared_txns_.begin(); pit != prepared_txns_.end(); ++pit) {
                    if (pit->second->txn_id == rec.txn_id) {
                        (void)mvcc_manager_.mark_committed(rec.txn_id);
                        prepared_txns_.erase(pit);
                        break;
                    }
                }
            }
            ++stats.committed_txns;
            break;
        case LogRecordType::ABORT:
            loser_txns.erase(rec.txn_id);
            if (!prepared_txns_.empty()) {
                for (auto pit = prepared_txns_.begin(); pit != prepared_txns_.end(); ++pit) {
                    if (pit->second->txn_id == rec.txn_id) {
                        mvcc_manager_.mark_aborted(rec.txn_id);
                        prepared_txns_.erase(pit);
                        break;
                    }
                }
            }
            ++stats.aborted_txns;
            break;
        case LogRecordType::CHECKPOINT:
            // Do not blindly clear dirty_page_table on a fuzzy checkpoint; Redo
            // skips already-flushed pages via page_lsn >= rec.lsn.
            break;
        }
    }

    // Recover high-water marks (max_txn_id, max_lsn) from the .db pages themselves
    // so that a checkpointed .db file is self-contained even without a .db.wal file.
    if (auto* dm = buffer_pool_->disk_manager(); dm != nullptr) {
        const PageID total_pages = dm->num_pages();
        std::array<std::byte, PAGE_SIZE> page_buf{};
        for (PageID pid = 0; pid < total_pages; ++pid) {
            if (!dm->read_page(pid, page_buf)) {
                continue;
            }
            max_lsn = std::max(max_lsn, storage::read_page_lsn(page_buf));
            storage::ConstSlottedPage sp(page_buf);
            if ((sp.flags() & storage::PAGE_FLAG_HEAP) == 0U) {
                continue;
            }
            const uint16_t slots = sp.slot_count();
            if (storage::SlottedPage::HEADER_SIZE +
                    static_cast<std::size_t>(slots) * storage::SlottedPage::SLOT_SIZE >
                PAGE_SIZE) {
                continue;
            }
            for (SlotID sid = 0; sid < slots; ++sid) {
                if (sp.is_slot_deleted(sid) || sp.is_slot_forwarded(sid)) {
                    continue;
                }
                auto tup = sp.get_tuple(sid);
                if (!tup || !MvccManager::has_mvcc_header(*tup)) {
                    continue;
                }
                const MvccHeader hdr = MvccManager::decode_header(*tup);
                if (hdr.xmin != INVALID_TXN_ID) {
                    max_txn_id = std::max(max_txn_id, hdr.xmin);
                }
                if (hdr.xmax != INVALID_TXN_ID) {
                    max_txn_id = std::max(max_txn_id, hdr.xmax);
                }
            }
        }
    }

    wal_manager_->set_next_lsn(max_lsn + 1);
    next_txn_id_.store(max_txn_id + 1, std::memory_order_release);

    // Reconstruct write_set for surviving 2PC prepared transactions by walking
    // their prev_lsn chain back to BEGIN (respecting CLRs / undo_next_lsn).
    for (auto& [gid, ptxn] : prepared_txns_) {
        (void)gid;
        std::vector<UndoEntry> reversed_ops;
        LSN cur = ptxn->last_lsn;
        while (cur != INVALID_LSN) {
            auto idx_it = lsn_to_index.find(cur);
            if (idx_it == lsn_to_index.end()) {
                break;
            }
            const LogRecord& rec = records[idx_it->second];
            if (rec.type == LogRecordType::BEGIN) {
                break;
            }
            if (rec.type == LogRecordType::CLR) {
                cur = rec.undo_next_lsn;
                continue;
            }
            if (rec.type == LogRecordType::INSERT || rec.type == LogRecordType::UPDATE ||
                rec.type == LogRecordType::DELETE || rec.type == LogRecordType::FORWARD ||
                rec.type == LogRecordType::BTREE_INSERT ||
                rec.type == LogRecordType::BTREE_DELETE) {
                reversed_ops.push_back(UndoEntry{
                    rec.type,
                    rec.lsn,
                    rec.prev_lsn,
                    rec.page_id,
                    rec.slot_id,
                    rec.type == LogRecordType::BTREE_INSERT ? rec.after_image : rec.before_image,
                });
            }
            cur = rec.prev_lsn;
        }
        std::reverse(reversed_ops.begin(), reversed_ops.end());
        ptxn->write_set = std::move(reversed_ops);
        // Re-acquire exclusive tuple locks for surviving in-doubt 2PC transactions
        // so concurrent transactions cannot overwrite their uncommitted writes.
        for (const auto& op : ptxn->write_set) {
            if (op.page_id != INVALID_PAGE_ID && op.slot_id != FULL_PAGE_SLOT) {
                (void)lock_manager_.lock(
                    ptxn->txn_id, LockResource::tuple(RID{op.page_id, op.slot_id}), LockMode::X);
            }
        }
    }

    // ---- Phase 2: Redo ----
    if (!dirty_page_table.empty()) {
        LSN redo_start = max_lsn;
        for (const auto& [pid, rec_lsn] : dirty_page_table) {
            (void)pid;
            redo_start = std::min(redo_start, rec_lsn);
        }

        for (const auto& rec : records) {
            if (rec.lsn < redo_start) {
                continue;
            }
            if (rec.type != LogRecordType::INSERT && rec.type != LogRecordType::UPDATE &&
                rec.type != LogRecordType::DELETE && rec.type != LogRecordType::FORWARD &&
                rec.type != LogRecordType::BTREE_INSERT &&
                rec.type != LogRecordType::BTREE_DELETE && rec.type != LogRecordType::CLR) {
                continue;
            }
            auto dpt_it = dirty_page_table.find(rec.page_id);
            if (dpt_it == dirty_page_table.end() || rec.lsn < dpt_it->second) {
                continue;
            }

            // Check if redo is actually needed so stats.redone_ops counts applied pages.
            if (auto res = buffer_pool_->disk_manager()->ensure_page_exists(rec.page_id); !res) {
                return std::unexpected(res.error());
            }
            bool needs_redo = false;
            {
                auto rguard = buffer_pool_->fetch_page_read(rec.page_id);
                if (!rguard) {
                    return std::unexpected(rguard.error());
                }
                needs_redo = storage::read_page_lsn(rguard->data()) < rec.lsn;
            }
            if (needs_redo) {
                if (auto res = apply_redo_record(rec); !res) {
                    return std::unexpected(res.error());
                }
                ++stats.redone_ops;
            }
        }
    }

    // ---- Phase 3: Undo ----
    if (!loser_txns.empty()) {
        using UndoWorkItem = std::pair<LSN, TxnID>;
        std::priority_queue<UndoWorkItem> to_undo;
        std::unordered_map<TxnID, LSN> txn_last_lsn;

        for (const auto& [tid, last_lsn] : loser_txns) {
            to_undo.emplace(last_lsn, tid);
            txn_last_lsn[tid] = last_lsn;
        }

        while (!to_undo.empty()) {
            const auto [cur_lsn, tid] = to_undo.top();
            to_undo.pop();

            auto idx_it = lsn_to_index.find(cur_lsn);
            if (idx_it == lsn_to_index.end()) {
                continue;
            }
            const LogRecord& rec = records[idx_it->second];

            if (rec.type == LogRecordType::BEGIN) {
                LogRecord abort_rec{};
                abort_rec.txn_id = tid;
                abort_rec.prev_lsn = txn_last_lsn[tid];
                abort_rec.type = LogRecordType::ABORT;
                auto abort_lsn = wal_manager_->append_record(abort_rec);
                if (!abort_lsn) {
                    return std::unexpected(abort_lsn.error());
                }
                txn_last_lsn[tid] = *abort_lsn;
                ++stats.aborted_txns;
                continue;
            }

            if (rec.type == LogRecordType::CLR) {
                if (rec.undo_next_lsn != INVALID_LSN) {
                    to_undo.emplace(rec.undo_next_lsn, tid);
                } else {
                    LogRecord abort_rec{};
                    abort_rec.txn_id = tid;
                    abort_rec.prev_lsn = txn_last_lsn[tid];
                    abort_rec.type = LogRecordType::ABORT;
                    auto abort_lsn = wal_manager_->append_record(abort_rec);
                    if (!abort_lsn) {
                        return std::unexpected(abort_lsn.error());
                    }
                    txn_last_lsn[tid] = *abort_lsn;
                    ++stats.aborted_txns;
                }
                continue;
            }

            if (rec.type == LogRecordType::INSERT || rec.type == LogRecordType::UPDATE ||
                rec.type == LogRecordType::DELETE || rec.type == LogRecordType::FORWARD ||
                rec.type == LogRecordType::BTREE_INSERT ||
                rec.type == LogRecordType::BTREE_DELETE) {
                LogRecord clr{};
                clr.txn_id = tid;
                clr.prev_lsn = txn_last_lsn[tid];
                clr.type = LogRecordType::CLR;
                clr.undo_next_lsn = rec.prev_lsn;
                clr.page_id = rec.page_id;
                clr.slot_id = rec.slot_id;

                const std::vector<std::byte>& undo_img =
                    (rec.type == LogRecordType::BTREE_INSERT) ? rec.after_image : rec.before_image;

                if (rec.slot_id == FULL_PAGE_SLOT) {
                    clr.clr_action = ClrAction::UNDO_PAGE_WRITE;
                    clr.after_image = rec.before_image;
                } else if (rec.type == LogRecordType::INSERT) {
                    clr.clr_action = ClrAction::UNDO_INSERT;
                } else if (rec.type == LogRecordType::UPDATE) {
                    clr.clr_action = ClrAction::UNDO_UPDATE;
                    clr.after_image = rec.before_image;
                } else if (rec.type == LogRecordType::DELETE) {
                    clr.clr_action = ClrAction::UNDO_DELETE;
                    clr.after_image = rec.before_image;
                } else if (rec.type == LogRecordType::FORWARD) {
                    clr.clr_action = ClrAction::UNDO_FORWARD;
                    clr.after_image = rec.before_image;
                } else if (rec.type == LogRecordType::BTREE_INSERT) {
                    clr.clr_action = ClrAction::UNDO_BTREE_INSERT;
                    clr.after_image = rec.after_image;
                } else if (rec.type == LogRecordType::BTREE_DELETE) {
                    clr.clr_action = ClrAction::UNDO_BTREE_DELETE;
                    clr.after_image = rec.before_image;
                }

                auto clr_lsn = wal_manager_->append_record(clr);
                if (!clr_lsn) {
                    return std::unexpected(clr_lsn.error());
                }
                txn_last_lsn[tid] = *clr_lsn;

                if (auto res = apply_undo_mutation(rec.type, rec.page_id, rec.slot_id, undo_img,
                                                   *clr_lsn);
                    !res) {
                    return std::unexpected(res.error());
                }
                ++stats.undone_ops;

                if (rec.prev_lsn != INVALID_LSN) {
                    to_undo.emplace(rec.prev_lsn, tid);
                } else {
                    LogRecord abort_rec{};
                    abort_rec.txn_id = tid;
                    abort_rec.prev_lsn = txn_last_lsn[tid];
                    abort_rec.type = LogRecordType::ABORT;
                    auto abort_lsn = wal_manager_->append_record(abort_rec);
                    if (!abort_lsn) {
                        return std::unexpected(abort_lsn.error());
                    }
                    txn_last_lsn[tid] = *abort_lsn;
                    ++stats.aborted_txns;
                }
            }
        }
    }

    if (stats.redone_ops > 0 || stats.undone_ops > 0) {
        if (auto res = wal_manager_->flush_all(); !res) {
            return std::unexpected(res.error());
        }
        if (auto res = buffer_pool_->flush_all(); !res) {
            return std::unexpected(res.error());
        }
    }

    return stats;
}

std::size_t TransactionManager::active_txn_count() const noexcept
{
    std::lock_guard lock(mutex_);
    return active_txns_.size();
}

bool TransactionManager::has_pending_transactions() const
{
    std::lock_guard lock(mutex_);
    return !active_txns_.empty() || !prepared_txns_.empty();
}

} // namespace tinydb::transaction
