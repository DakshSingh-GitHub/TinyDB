#include "tinydb/transaction/wal_manager.hpp"

#include <chrono>
#include <cstring>
#include <thread>

#include "tinydb/common/serializer.hpp"

namespace tinydb::transaction {

namespace {

inline constexpr std::size_t kWalBufferReserve = 256 * 1024;
inline constexpr std::size_t kGroupCommitCoalesceBytes = 64 * 1024;

// Fixed portion of WAL record:
//   magic(4) + total_len(4) + lsn(8) + prev_lsn(8) + txn_id(8) + type(1) + clr_action(1)
//   + undo_next_lsn(8) + page_id(4) + slot_id(2) + before_len(4) + after_len(4) + crc32(4) = 60 bytes
inline constexpr std::size_t kWalRecordOverhead = 60;

Result<void> append_encoded_record(std::vector<std::byte>& dst, const LogRecord& rec)
{
    const std::size_t total_len =
        kWalRecordOverhead + rec.before_image.size() + rec.after_image.size();
    const std::size_t old_size = dst.size();
    dst.resize(old_size + total_len);
    std::span<std::byte> slice(dst.data() + old_size, total_len);
    BinaryWriter w(slice);

    auto fail = [&](const Error& err) -> Result<void> {
        dst.resize(old_size);
        return std::unexpected(err);
    };

    if (auto r = w.write_u32(WAL_MAGIC); !r) return fail(r.error());
    if (auto r = w.write_u32(static_cast<uint32_t>(total_len)); !r) return fail(r.error());
    if (auto r = w.write_u64(rec.lsn); !r) return fail(r.error());
    if (auto r = w.write_u64(rec.prev_lsn); !r) return fail(r.error());
    if (auto r = w.write_u64(rec.txn_id); !r) return fail(r.error());
    if (auto r = w.write_u8(static_cast<uint8_t>(rec.type)); !r) return fail(r.error());
    if (auto r = w.write_u8(static_cast<uint8_t>(rec.clr_action)); !r) return fail(r.error());
    if (auto r = w.write_u64(rec.undo_next_lsn); !r) return fail(r.error());
    if (auto r = w.write_u32(rec.page_id); !r) return fail(r.error());
    if (auto r = w.write_u16(rec.slot_id); !r) return fail(r.error());
    if (auto r = w.write_u32(static_cast<uint32_t>(rec.before_image.size())); !r) {
        return fail(r.error());
    }
    if (auto r = w.write_bytes(rec.before_image); !r) return fail(r.error());
    if (auto r = w.write_u32(static_cast<uint32_t>(rec.after_image.size())); !r) {
        return fail(r.error());
    }
    if (auto r = w.write_bytes(rec.after_image); !r) return fail(r.error());

    const uint32_t crc = compute_crc32(slice.first(total_len - 4));
    if (auto r = w.write_u32(crc); !r) return fail(r.error());
    return {};
}

} // namespace

WALManager::WALManager(storage::DiskManager* disk_manager, bool sync_on_flush,
                       uint32_t group_commit_linger_us)
    : disk_manager_(disk_manager)
    , sync_on_flush_(sync_on_flush)
    , group_commit_linger_us_(group_commit_linger_us)
{
    log_buffer_.reserve(kWalBufferReserve);
    flush_buffer_.reserve(kWalBufferReserve);
}

Result<LSN> WALManager::append_record(LogRecord& record)
{
    std::lock_guard lock(mutex_);
    const LSN assigned = next_lsn_.fetch_add(1, std::memory_order_relaxed);
    record.lsn = assigned;

    if (auto res = append_encoded_record(log_buffer_, record); !res) {
        return std::unexpected(res.error());
    }
    buffered_max_lsn_ = assigned;
    return assigned;
}

Result<void> WALManager::flush_locked()
{
    LSN batch_max_lsn = INVALID_LSN;
    {
        std::lock_guard buf_lock(mutex_);
        if (log_buffer_.empty()) {
            return {};
        }
        flush_buffer_.clear();
        flush_buffer_.swap(log_buffer_);
        batch_max_lsn = buffered_max_lsn_;
    }

    auto res = disk_manager_->append_wal(flush_buffer_);
    if (!res) {
        flush_buffer_.clear();
        return std::unexpected(res.error());
    }
    if (sync_on_flush_) {
        if (auto sres = disk_manager_->sync_wal(); !sres) {
            flush_buffer_.clear();
            return sres;
        }
    }
    flush_buffer_.clear();
    flush_count_.fetch_add(1, std::memory_order_relaxed);
    flushed_lsn_.store(batch_max_lsn, std::memory_order_release);
    return {};
}

Result<void> WALManager::flush_to(LSN target_lsn)
{
    if (target_lsn == INVALID_LSN ||
        flushed_lsn_.load(std::memory_order_acquire) >= target_lsn) {
        return {};
    }
    // Group commit: serialize disk flush on flush_mutex_ while allowing concurrent
    // transactions to keep appending to log_buffer_ under mutex_.
    std::lock_guard flush_lock(flush_mutex_);
    if (flushed_lsn_.load(std::memory_order_acquire) >= target_lsn) {
        return {};
    }
    if (group_commit_linger_us_ > 0 && sync_on_flush_) {
        std::size_t pending_bytes = 0;
        {
            std::lock_guard buf_lock(mutex_);
            pending_bytes = log_buffer_.size();
        }
        if (pending_bytes < kGroupCommitCoalesceBytes) {
            std::this_thread::sleep_for(std::chrono::microseconds(group_commit_linger_us_));
        }
    }
    return flush_locked();
}

Result<void> WALManager::flush_all()
{
    std::lock_guard flush_lock(flush_mutex_);
    return flush_locked();
}

Result<std::vector<LogRecord>> WALManager::read_all_records() const
{
    auto raw = disk_manager_->read_wal();
    if (!raw) {
        return std::unexpected(raw.error());
    }

    std::vector<LogRecord> records;
    const auto& bytes = *raw;
    std::size_t pos = 0;

    while (pos + kWalRecordOverhead <= bytes.size()) {
        BinaryReader hdr(std::span<const std::byte>(bytes.data() + pos, bytes.size() - pos));
        auto magic = hdr.read_u32();
        auto total_len = hdr.read_u32();
        if (!magic || !total_len || *magic != WAL_MAGIC) {
            // Torn or corrupted tail record: stop cleanly at last valid record.
            break;
        }
        if (*total_len < kWalRecordOverhead || pos + *total_len > bytes.size()) {
            // Truncated record at EOF (crash mid-write).
            break;
        }

        const std::span<const std::byte> record_span(bytes.data() + pos, *total_len);
        const uint32_t expected_crc =
            compute_crc32(record_span.first(*total_len - 4));

        BinaryReader crc_reader(record_span.last(4));
        auto stored_crc = crc_reader.read_u32();
        if (!stored_crc || *stored_crc != expected_crc) {
            // Checksum mismatch on tail record: stop cleanly.
            break;
        }

        BinaryReader r(record_span.subspan(8, *total_len - 12));
        LogRecord rec{};
        auto lsn = r.read_u64();
        auto prev_lsn = r.read_u64();
        auto txn_id = r.read_u64();
        auto type = r.read_u8();
        auto clr_action = r.read_u8();
        auto undo_next = r.read_u64();
        auto page_id = r.read_u32();
        auto slot_id = r.read_u16();
        auto before_len = r.read_u32();
        if (!lsn || !prev_lsn || !txn_id || !type || !clr_action || !undo_next || !page_id ||
            !slot_id || !before_len) {
            break;
        }
        auto before_bytes = r.read_bytes(*before_len);
        if (!before_bytes) {
            break;
        }
        auto after_len = r.read_u32();
        if (!after_len) {
            break;
        }
        auto after_bytes = r.read_bytes(*after_len);
        if (!after_bytes) {
            break;
        }

        rec.lsn = *lsn;
        rec.prev_lsn = *prev_lsn;
        rec.txn_id = *txn_id;
        rec.type = static_cast<LogRecordType>(*type);
        rec.clr_action = static_cast<ClrAction>(*clr_action);
        rec.undo_next_lsn = *undo_next;
        rec.page_id = *page_id;
        rec.slot_id = *slot_id;
        rec.before_image.assign(before_bytes->begin(), before_bytes->end());
        rec.after_image.assign(after_bytes->begin(), after_bytes->end());

        records.push_back(std::move(rec));
        pos += *total_len;
    }

    return records;
}

Result<void> WALManager::truncate()
{
    std::scoped_lock lock(flush_mutex_, mutex_);
    log_buffer_.clear();
    return disk_manager_->truncate_wal(0);
}

void WALManager::set_next_lsn(LSN lsn) noexcept
{
    std::lock_guard lock(mutex_);
    if (lsn > next_lsn_.load(std::memory_order_relaxed)) {
        next_lsn_.store(lsn, std::memory_order_release);
    }
    if (lsn > 1 && flushed_lsn_.load(std::memory_order_relaxed) < lsn - 1) {
        flushed_lsn_.store(lsn - 1, std::memory_order_release);
        buffered_max_lsn_ = lsn - 1;
    }
}

} // namespace tinydb::transaction
