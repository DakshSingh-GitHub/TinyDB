#include "tinydb/storage/slotted_page.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include "tinydb/common/serializer.hpp"

namespace tinydb::storage {

namespace {

inline constexpr std::size_t OFF_LSN = 0;
inline constexpr std::size_t OFF_PAGE_ID = 8;
inline constexpr std::size_t OFF_NEXT_PAGE = 12;
inline constexpr std::size_t OFF_PREV_PAGE = 16;
inline constexpr std::size_t OFF_SLOT_COUNT = 20;
inline constexpr std::size_t OFF_FREE_SPACE_OFF = 22;
inline constexpr std::size_t OFF_FLAGS = 24;
inline constexpr std::size_t OFF_CHECKSUM = 26;

uint16_t load_u16(std::span<const std::byte, PAGE_SIZE> buf, std::size_t off) noexcept
{
    const auto b0 = static_cast<uint16_t>(static_cast<uint8_t>(buf[off]));
    const auto b1 = static_cast<uint16_t>(static_cast<uint8_t>(buf[off + 1]));
    return static_cast<uint16_t>(b0 | (b1 << 8U));
}

uint32_t load_u32(std::span<const std::byte, PAGE_SIZE> buf, std::size_t off) noexcept
{
    uint32_t v = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        v |= static_cast<uint32_t>(static_cast<uint8_t>(buf[off + i])) << (i * 8U);
    }
    return v;
}

uint64_t load_u64(std::span<const std::byte, PAGE_SIZE> buf, std::size_t off) noexcept
{
    uint64_t v = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(static_cast<uint8_t>(buf[off + i])) << (i * 8U);
    }
    return v;
}

void store_u16(std::span<std::byte, PAGE_SIZE> buf, std::size_t off, uint16_t v) noexcept
{
    buf[off] = static_cast<std::byte>(v & 0xFFU);
    buf[off + 1] = static_cast<std::byte>((v >> 8U) & 0xFFU);
}

void store_u32(std::span<std::byte, PAGE_SIZE> buf, std::size_t off, uint32_t v) noexcept
{
    for (std::size_t i = 0; i < 4; ++i) {
        buf[off + i] = static_cast<std::byte>((v >> (i * 8U)) & 0xFFU);
    }
}

void store_u64(std::span<std::byte, PAGE_SIZE> buf, std::size_t off, uint64_t v) noexcept
{
    for (std::size_t i = 0; i < 8; ++i) {
        buf[off + i] = static_cast<std::byte>((v >> (i * 8U)) & 0xFFU);
    }
}

} // namespace

LSN read_page_lsn(std::span<const std::byte, PAGE_SIZE> page_bytes) noexcept
{
    return load_u64(page_bytes, OFF_LSN);
}

void write_page_lsn(std::span<std::byte, PAGE_SIZE> page_bytes, LSN lsn) noexcept
{
    store_u64(page_bytes, OFF_LSN, lsn);
}

uint16_t compute_page_checksum16(std::span<const std::byte, PAGE_SIZE> page_bytes,
                                 std::size_t checksum_offset) noexcept
{
    const uint32_t crc = compute_page_crc32_masked(page_bytes, checksum_offset);
    const uint16_t folded = static_cast<uint16_t>((crc >> 16U) ^ (crc & 0xFFFFU));
    return folded == 0U ? static_cast<uint16_t>(0xFFFFU) : folded;
}

namespace {

inline constexpr std::size_t OFF_BTREE_FLAGS_LEAF = 24;
inline constexpr std::size_t OFF_BTREE_KEY_TYPE = 28;
inline constexpr std::size_t OFF_BTREE_IS_UNIQUE = 29;
inline constexpr std::size_t OFF_BTREE_CHECKSUM = 30;
inline constexpr std::size_t OFF_OVERFLOW_CHUNK_LEN = 12;
inline constexpr std::size_t OFF_OVERFLOW_FLAGS = 14;
inline constexpr uint16_t OVERFLOW_MAX_CHUNK_LEN = 4080U;

std::optional<std::size_t> detect_checksum_offset(
    PageID page_id, std::span<const std::byte, PAGE_SIZE> page_bytes) noexcept
{
    if (page_id == CATALOG_PAGE_ID) {
        return std::nullopt;
    }
    const uint16_t heap_flags = load_u16(page_bytes, OFF_FLAGS);
    if (heap_flags == static_cast<uint16_t>(PAGE_FLAG_HEAP | PAGE_FLAG_CHECKSUM)) {
        const uint16_t fso = load_u16(page_bytes, OFF_FREE_SPACE_OFF);
        if (fso >= SlottedPage::HEADER_SIZE && fso <= PAGE_SIZE) {
            return OFF_CHECKSUM;
        }
    }
    const uint16_t overflow_flags = load_u16(page_bytes, OFF_OVERFLOW_FLAGS);
    if (overflow_flags == PAGE_FLAG_OVERFLOW &&
        load_u16(page_bytes, OFF_OVERFLOW_CHUNK_LEN) <= OVERFLOW_MAX_CHUNK_LEN) {
        return std::nullopt;
    }
    const uint32_t stored_pid = load_u32(page_bytes, OFF_PAGE_ID);
    const uint16_t btree_flags_leaf = load_u16(page_bytes, OFF_BTREE_FLAGS_LEAF);
    const auto key_type = static_cast<uint8_t>(page_bytes[OFF_BTREE_KEY_TYPE]);
    const auto is_unique = static_cast<uint8_t>(page_bytes[OFF_BTREE_IS_UNIQUE]);
    if (stored_pid == page_id && (btree_flags_leaf & 0x00FFU) <= 1U && key_type <= 8U &&
        is_unique <= 1U) {
        return OFF_BTREE_CHECKSUM;
    }
    return std::nullopt;
}

} // namespace

void update_page_checksum_for_io(PageID page_id,
                                 std::span<std::byte, PAGE_SIZE> page_bytes) noexcept
{
    const auto off = detect_checksum_offset(page_id, page_bytes);
    if (!off) {
        return;
    }
    store_u16(page_bytes, *off, compute_page_checksum16(page_bytes, *off));
}

bool verify_page_checksum_for_io(PageID page_id,
                                 std::span<const std::byte, PAGE_SIZE> page_bytes) noexcept
{
    const auto off = detect_checksum_offset(page_id, page_bytes);
    if (!off) {
        return true;
    }
    const uint16_t stored = load_u16(page_bytes, *off);
    if (stored == 0U) {
        return true; // Legacy v1 page without checksum
    }
    return stored == compute_page_checksum16(page_bytes, *off);
}

void update_heap_page_checksum(std::span<std::byte, PAGE_SIZE> page_bytes) noexcept
{
    const uint16_t flags = load_u16(page_bytes, OFF_FLAGS);
    if (flags != static_cast<uint16_t>(PAGE_FLAG_HEAP | PAGE_FLAG_CHECKSUM)) {
        return;
    }
    const uint16_t fso = load_u16(page_bytes, OFF_FREE_SPACE_OFF);
    if (fso < SlottedPage::HEADER_SIZE || fso > PAGE_SIZE) {
        return;
    }
    store_u16(page_bytes, OFF_CHECKSUM, compute_page_checksum16(page_bytes, OFF_CHECKSUM));
}

bool verify_heap_page_checksum(std::span<const std::byte, PAGE_SIZE> page_bytes) noexcept
{
    const uint16_t flags = load_u16(page_bytes, OFF_FLAGS);
    if (flags != static_cast<uint16_t>(PAGE_FLAG_HEAP | PAGE_FLAG_CHECKSUM)) {
        return true;
    }
    const uint16_t fso = load_u16(page_bytes, OFF_FREE_SPACE_OFF);
    if (fso < SlottedPage::HEADER_SIZE || fso > PAGE_SIZE) {
        return true;
    }
    const uint16_t stored = load_u16(page_bytes, OFF_CHECKSUM);
    if (stored == 0U) {
        return true; // Legacy v1 page without checksum
    }
    return stored == compute_page_checksum16(page_bytes, OFF_CHECKSUM);
}

void SlottedPage::init(PageID page_id, uint16_t flags) noexcept
{
    std::memset(data_.data(), 0, PAGE_SIZE);
    set_lsn(INVALID_LSN);
    set_page_id(page_id);
    set_next_page_id(INVALID_PAGE_ID);
    set_prev_page_id(INVALID_PAGE_ID);
    set_slot_count(0);
    set_free_space_offset(static_cast<uint16_t>(PAGE_SIZE));
    set_flags(static_cast<uint16_t>(flags | PAGE_FLAG_CHECKSUM));
}

LSN SlottedPage::lsn() const noexcept { return load_u64(data_, OFF_LSN); }
void SlottedPage::set_lsn(LSN value) noexcept { store_u64(data_, OFF_LSN, value); }

PageID SlottedPage::page_id() const noexcept { return load_u32(data_, OFF_PAGE_ID); }
void SlottedPage::set_page_id(PageID value) noexcept { store_u32(data_, OFF_PAGE_ID, value); }

PageID SlottedPage::next_page_id() const noexcept { return load_u32(data_, OFF_NEXT_PAGE); }
void SlottedPage::set_next_page_id(PageID value) noexcept { store_u32(data_, OFF_NEXT_PAGE, value); }

PageID SlottedPage::prev_page_id() const noexcept { return load_u32(data_, OFF_PREV_PAGE); }
void SlottedPage::set_prev_page_id(PageID value) noexcept { store_u32(data_, OFF_PREV_PAGE, value); }

uint16_t SlottedPage::slot_count() const noexcept { return load_u16(data_, OFF_SLOT_COUNT); }
void SlottedPage::set_slot_count(uint16_t count) noexcept { store_u16(data_, OFF_SLOT_COUNT, count); }

uint16_t SlottedPage::free_space_offset() const noexcept
{
    return load_u16(data_, OFF_FREE_SPACE_OFF);
}
void SlottedPage::set_free_space_offset(uint16_t offset) noexcept
{
    store_u16(data_, OFF_FREE_SPACE_OFF, offset);
}

uint16_t SlottedPage::flags() const noexcept { return load_u16(data_, OFF_FLAGS); }
void SlottedPage::set_flags(uint16_t value) noexcept { store_u16(data_, OFF_FLAGS, value); }

SlottedPage::SlotEntry SlottedPage::read_slot(SlotID slot_id) const noexcept
{
    const std::size_t pos = HEADER_SIZE + static_cast<std::size_t>(slot_id) * SLOT_SIZE;
    return SlotEntry{load_u16(data_, pos), load_u16(data_, pos + 2)};
}

void SlottedPage::write_slot(SlotID slot_id, SlotEntry entry) noexcept
{
    const std::size_t pos = HEADER_SIZE + static_cast<std::size_t>(slot_id) * SLOT_SIZE;
    store_u16(data_, pos, entry.offset);
    store_u16(data_, pos + 2, entry.raw_length);
}

std::size_t SlottedPage::free_space() const noexcept
{
    const std::size_t dir_end = HEADER_SIZE + static_cast<std::size_t>(slot_count()) * SLOT_SIZE;
    const std::size_t fso = free_space_offset();
    if (fso <= dir_end) {
        return 0;
    }
    return fso - dir_end;
}

std::size_t SlottedPage::reclaimable_free_space() const noexcept
{
    const uint16_t count = slot_count();
    const std::size_t dir_end = HEADER_SIZE + static_cast<std::size_t>(count) * SLOT_SIZE;
    std::size_t live_bytes = 0;
    for (uint16_t i = 0; i < count; ++i) {
        const auto s = read_slot(i);
        if (!s.is_tombstone()) {
            live_bytes += s.length();
        }
    }
    if (PAGE_SIZE <= dir_end + live_bytes) {
        return 0;
    }
    return PAGE_SIZE - dir_end - live_bytes;
}

bool SlottedPage::is_slot_deleted(SlotID slot_id) const noexcept
{
    if (slot_id >= slot_count()) {
        return true;
    }
    return read_slot(slot_id).is_tombstone();
}

bool SlottedPage::is_slot_forwarded(SlotID slot_id) const noexcept
{
    if (slot_id >= slot_count()) {
        return false;
    }
    const auto s = read_slot(slot_id);
    return !s.is_tombstone() && s.is_forwarded();
}

std::optional<RID> SlottedPage::forwarded_rid(SlotID slot_id) const noexcept
{
    if (!is_slot_forwarded(slot_id)) {
        return std::nullopt;
    }
    const auto s = read_slot(slot_id);
    if (s.length() != 6 || static_cast<std::size_t>(s.offset) + 6 > PAGE_SIZE) {
        return std::nullopt;
    }
    return RID{load_u32(data_, s.offset), load_u16(data_, s.offset + 4)};
}

Result<void> SlottedPage::compact()
{
    const uint16_t count = slot_count();
    const std::size_t dir_size = static_cast<std::size_t>(count) * SLOT_SIZE;
    if (dir_size > PAGE_SIZE - HEADER_SIZE) {
        return make_error(ErrorCode::CorruptPage, "Slot directory exceeds page size");
    }

    const std::size_t dir_end = HEADER_SIZE + dir_size;
    const std::size_t available_space = PAGE_SIZE - dir_end;
    std::size_t total_live_bytes = 0;

    for (uint16_t i = 0; i < count; ++i) {
        const auto s = read_slot(i);
        if (s.is_tombstone()) {
            continue;
        }
        const std::size_t len = s.length();
        const std::size_t end = static_cast<std::size_t>(s.offset) + len;
        if (end > PAGE_SIZE) {
            return make_error(ErrorCode::CorruptPage, "Slot offset/length exceeds page boundary");
        }
        total_live_bytes += len;
        if (total_live_bytes > available_space) {
            return make_error(ErrorCode::CorruptPage,
                              "Total live payload bytes exceed available page space");
        }
    }

    std::array<std::byte, PAGE_SIZE> temp{};
    std::memcpy(temp.data(), data_.data(), dir_end);

    uint16_t write_pos = static_cast<uint16_t>(PAGE_SIZE);
    for (uint16_t i = 0; i < count; ++i) {
        auto s = read_slot(i);
        if (s.is_tombstone()) {
            s.offset = 0;
            s.raw_length = SLOT_FLAG_TOMBSTONE;
            const std::size_t pos = HEADER_SIZE + static_cast<std::size_t>(i) * SLOT_SIZE;
            store_u16(temp, pos, s.offset);
            store_u16(temp, pos + 2, s.raw_length);
            continue;
        }
        const uint16_t len = s.length();
        write_pos = static_cast<uint16_t>(write_pos - len);
        if (len > 0) {
            std::memcpy(temp.data() + write_pos, data_.data() + s.offset, len);
        }
        s.offset = write_pos;
        const std::size_t pos = HEADER_SIZE + static_cast<std::size_t>(i) * SLOT_SIZE;
        store_u16(temp, pos, s.offset);
        store_u16(temp, pos + 2, s.raw_length);
    }

    store_u16(temp, OFF_FREE_SPACE_OFF, write_pos);
    std::memcpy(data_.data(), temp.data(), PAGE_SIZE);
    return {};
}

Result<SlotID> SlottedPage::insert_tuple(std::span<const std::byte> tuple_bytes)
{
    if (tuple_bytes.size() > PAGE_SIZE - HEADER_SIZE - SLOT_SIZE) {
        return make_error(ErrorCode::InvalidArgument, "Tuple exceeds maximum slotted page capacity");
    }

    const std::size_t needed = tuple_bytes.size() + SLOT_SIZE;
    if (free_space() < needed) {
        if (reclaimable_free_space() >= needed) {
            if (auto res = compact(); !res) {
                return std::unexpected(res.error());
            }
        } else {
            return make_error(ErrorCode::OutOfMemory, "Not enough free space in SlottedPage");
        }
    }

    const uint16_t slot_id = slot_count();
    const auto new_offset = static_cast<uint16_t>(free_space_offset() - tuple_bytes.size());
    if (!tuple_bytes.empty()) {
        std::memcpy(data_.data() + new_offset, tuple_bytes.data(), tuple_bytes.size());
    }
    set_free_space_offset(new_offset);
    set_slot_count(static_cast<uint16_t>(slot_id + 1));
    write_slot(slot_id, SlotEntry{new_offset, static_cast<uint16_t>(tuple_bytes.size())});
    return slot_id;
}

Result<void> SlottedPage::insert_tuple_at(SlotID slot_id, std::span<const std::byte> tuple_bytes)
{
    if (tuple_bytes.size() > PAGE_SIZE - HEADER_SIZE - SLOT_SIZE) {
        return make_error(ErrorCode::InvalidArgument, "Tuple exceeds maximum slotted page capacity");
    }

    const uint16_t count = slot_count();
    if (slot_id > count) {
        // Extend slot directory with tombstones up to slot_id if replaying sparse slots.
        const std::size_t extra_slots = static_cast<std::size_t>(slot_id - count + 1) * SLOT_SIZE;
        if (free_space() < tuple_bytes.size() + extra_slots) {
            if (auto res = compact(); !res) {
                return res;
            }
            if (free_space() < tuple_bytes.size() + extra_slots) {
                return make_error(ErrorCode::OutOfMemory, "Not enough space for insert_tuple_at");
            }
        }
        for (uint16_t s = count; s < slot_id; ++s) {
            write_slot(s, SlotEntry{0, SLOT_FLAG_TOMBSTONE});
        }
        const auto new_offset = static_cast<uint16_t>(free_space_offset() - tuple_bytes.size());
        if (!tuple_bytes.empty()) {
            std::memcpy(data_.data() + new_offset, tuple_bytes.data(), tuple_bytes.size());
        }
        set_free_space_offset(new_offset);
        set_slot_count(static_cast<uint16_t>(slot_id + 1));
        write_slot(slot_id, SlotEntry{new_offset, static_cast<uint16_t>(tuple_bytes.size())});
        return {};
    }

    if (slot_id == count) {
        const std::size_t needed = tuple_bytes.size() + SLOT_SIZE;
        if (free_space() < needed) {
            if (auto res = compact(); !res) {
                return res;
            }
            if (free_space() < needed) {
                return make_error(ErrorCode::OutOfMemory, "Not enough space for insert_tuple_at");
            }
        }
        const auto new_offset = static_cast<uint16_t>(free_space_offset() - tuple_bytes.size());
        if (!tuple_bytes.empty()) {
            std::memcpy(data_.data() + new_offset, tuple_bytes.data(), tuple_bytes.size());
        }
        set_free_space_offset(new_offset);
        set_slot_count(static_cast<uint16_t>(count + 1));
        write_slot(slot_id, SlotEntry{new_offset, static_cast<uint16_t>(tuple_bytes.size())});
        return {};
    }

    // Overwriting an existing slot (e.g. reviving a tombstoned slot during Undo of DELETE or Redo).
    const auto existing = read_slot(slot_id);
    if (!existing.is_tombstone() && tuple_bytes.size() <= existing.length()) {
        if (!tuple_bytes.empty()) {
            std::memcpy(data_.data() + existing.offset, tuple_bytes.data(), tuple_bytes.size());
        }
        write_slot(slot_id, SlotEntry{existing.offset, static_cast<uint16_t>(tuple_bytes.size())});
        return {};
    }

    // Verify enough space exists after reclaiming old slot before mutating/compacting.
    const std::size_t existing_len =
        (!existing.is_tombstone() && !existing.is_forwarded()) ? existing.length() : 0;
    if (free_space() < tuple_bytes.size() &&
        reclaimable_free_space() + existing_len < tuple_bytes.size()) {
        return make_error(ErrorCode::OutOfMemory, "Not enough space to restore slot");
    }

    // Mark tombstone first so compaction excludes the old payload if we need to compact.
    write_slot(slot_id, SlotEntry{0, SLOT_FLAG_TOMBSTONE});
    if (free_space() < tuple_bytes.size()) {
        if (auto res = compact(); !res) {
            return res;
        }
        if (free_space() < tuple_bytes.size()) {
            return make_error(ErrorCode::OutOfMemory, "Not enough space to restore slot");
        }
    }
    const auto new_offset = static_cast<uint16_t>(free_space_offset() - tuple_bytes.size());
    if (!tuple_bytes.empty()) {
        std::memcpy(data_.data() + new_offset, tuple_bytes.data(), tuple_bytes.size());
    }
    set_free_space_offset(new_offset);
    write_slot(slot_id, SlotEntry{new_offset, static_cast<uint16_t>(tuple_bytes.size())});
    return {};
}

Result<std::span<const std::byte>> SlottedPage::get_tuple(SlotID slot_id) const
{
    if (slot_id >= slot_count()) {
        return make_error(ErrorCode::KeyNotFound, "SlotID out of range");
    }
    const auto s = read_slot(slot_id);
    if (s.is_tombstone()) {
        return make_error(ErrorCode::KeyNotFound, "Slot is deleted (tombstone)");
    }
    if (s.is_forwarded()) {
        return make_error(ErrorCode::KeyNotFound, "Slot is forwarded to another page");
    }
    const std::size_t end = static_cast<std::size_t>(s.offset) + s.length();
    if (end > PAGE_SIZE) {
        return make_error(ErrorCode::CorruptPage, "Slot offset/length exceeds page boundary");
    }
    return std::span<const std::byte>(data_.data() + s.offset, s.length());
}

Result<void> SlottedPage::update_tuple(SlotID slot_id, std::span<const std::byte> tuple_bytes)
{
    if (slot_id >= slot_count()) {
        return make_error(ErrorCode::KeyNotFound, "SlotID out of range");
    }
    const auto existing = read_slot(slot_id);
    if (existing.is_tombstone()) {
        return make_error(ErrorCode::KeyNotFound, "Cannot update deleted slot");
    }

    // Fast path: in-place update when new payload fits in old space.
    if (!existing.is_forwarded() && tuple_bytes.size() <= existing.length()) {
        if (!tuple_bytes.empty()) {
            std::memcpy(data_.data() + existing.offset, tuple_bytes.data(), tuple_bytes.size());
        }
        write_slot(slot_id, SlotEntry{existing.offset, static_cast<uint16_t>(tuple_bytes.size())});
        return {};
    }

    // Try allocating fresh space on the same page (with compaction if needed).
    if (free_space() >= tuple_bytes.size()) {
        const auto new_offset = static_cast<uint16_t>(free_space_offset() - tuple_bytes.size());
        if (!tuple_bytes.empty()) {
            std::memcpy(data_.data() + new_offset, tuple_bytes.data(), tuple_bytes.size());
        }
        set_free_space_offset(new_offset);
        write_slot(slot_id, SlotEntry{new_offset, static_cast<uint16_t>(tuple_bytes.size())});
        return {};
    }

    // Check if compaction frees enough space (excluding the old slot's bytes).
    const std::size_t potential = reclaimable_free_space() + existing.length();
    if (potential < tuple_bytes.size()) {
        return make_error(ErrorCode::OutOfMemory, "Updated tuple does not fit in SlottedPage");
    }

    write_slot(slot_id, SlotEntry{0, SLOT_FLAG_TOMBSTONE});
    if (auto res = compact(); !res) {
        write_slot(slot_id, existing);
        return res;
    }
    const auto new_offset = static_cast<uint16_t>(free_space_offset() - tuple_bytes.size());
    if (!tuple_bytes.empty()) {
        std::memcpy(data_.data() + new_offset, tuple_bytes.data(), tuple_bytes.size());
    }
    set_free_space_offset(new_offset);
    write_slot(slot_id, SlotEntry{new_offset, static_cast<uint16_t>(tuple_bytes.size())});
    return {};
}

Result<void> SlottedPage::mark_forwarded(SlotID slot_id, RID target_rid)
{
    if (slot_id >= slot_count()) {
        return make_error(ErrorCode::KeyNotFound, "SlotID out of range");
    }
    std::array<std::byte, 6> rid_bytes{};
    for (std::size_t i = 0; i < 4; ++i) {
        rid_bytes[i] = static_cast<std::byte>((target_rid.page_id >> (i * 8U)) & 0xFFU);
    }
    rid_bytes[4] = static_cast<std::byte>(target_rid.slot_id & 0xFFU);
    rid_bytes[5] = static_cast<std::byte>((target_rid.slot_id >> 8U) & 0xFFU);

    if (auto res = update_tuple(slot_id, rid_bytes); !res) {
        return res;
    }
    auto entry = read_slot(slot_id);
    entry.raw_length = static_cast<uint16_t>(entry.length() | SLOT_FLAG_FORWARDED);
    write_slot(slot_id, entry);
    return {};
}

Result<void> SlottedPage::delete_tuple(SlotID slot_id)
{
    if (slot_id >= slot_count()) {
        return make_error(ErrorCode::KeyNotFound, "SlotID out of range");
    }
    const auto existing = read_slot(slot_id);
    if (existing.is_tombstone()) {
        return make_error(ErrorCode::KeyNotFound, "Slot already deleted");
    }
    write_slot(slot_id, SlotEntry{0, SLOT_FLAG_TOMBSTONE});
    return {};
}

// ConstSlottedPage methods
LSN ConstSlottedPage::lsn() const noexcept { return load_u64(data_, OFF_LSN); }
PageID ConstSlottedPage::page_id() const noexcept { return load_u32(data_, OFF_PAGE_ID); }
PageID ConstSlottedPage::next_page_id() const noexcept { return load_u32(data_, OFF_NEXT_PAGE); }
PageID ConstSlottedPage::prev_page_id() const noexcept { return load_u32(data_, OFF_PREV_PAGE); }
uint16_t ConstSlottedPage::slot_count() const noexcept { return load_u16(data_, OFF_SLOT_COUNT); }
uint16_t ConstSlottedPage::free_space_offset() const noexcept
{
    return load_u16(data_, OFF_FREE_SPACE_OFF);
}
uint16_t ConstSlottedPage::flags() const noexcept { return load_u16(data_, OFF_FLAGS); }

std::size_t ConstSlottedPage::free_space() const noexcept
{
    const std::size_t dir_end =
        SlottedPage::HEADER_SIZE + static_cast<std::size_t>(slot_count()) * SlottedPage::SLOT_SIZE;
    const std::size_t fso = free_space_offset();
    return fso > dir_end ? (fso - dir_end) : 0;
}

bool ConstSlottedPage::is_slot_deleted(SlotID slot_id) const noexcept
{
    if (slot_id >= slot_count()) {
        return true;
    }
    const std::size_t pos =
        SlottedPage::HEADER_SIZE + static_cast<std::size_t>(slot_id) * SlottedPage::SLOT_SIZE;
    const uint16_t raw_len = load_u16(data_, pos + 2);
    return (raw_len & SlottedPage::SLOT_FLAG_TOMBSTONE) != 0U;
}

bool ConstSlottedPage::is_slot_forwarded(SlotID slot_id) const noexcept
{
    if (slot_id >= slot_count()) {
        return false;
    }
    const std::size_t pos =
        SlottedPage::HEADER_SIZE + static_cast<std::size_t>(slot_id) * SlottedPage::SLOT_SIZE;
    const uint16_t raw_len = load_u16(data_, pos + 2);
    return (raw_len & SlottedPage::SLOT_FLAG_TOMBSTONE) == 0U &&
           (raw_len & SlottedPage::SLOT_FLAG_FORWARDED) != 0U;
}

std::optional<RID> ConstSlottedPage::forwarded_rid(SlotID slot_id) const noexcept
{
    if (!is_slot_forwarded(slot_id)) {
        return std::nullopt;
    }
    const std::size_t pos =
        SlottedPage::HEADER_SIZE + static_cast<std::size_t>(slot_id) * SlottedPage::SLOT_SIZE;
    const uint16_t offset = load_u16(data_, pos);
    const uint16_t len = load_u16(data_, pos + 2) & SlottedPage::SLOT_LENGTH_MASK;
    if (len != 6 || static_cast<std::size_t>(offset) + 6 > PAGE_SIZE) {
        return std::nullopt;
    }
    return RID{load_u32(data_, offset), load_u16(data_, offset + 4)};
}

Result<std::span<const std::byte>> ConstSlottedPage::get_tuple(SlotID slot_id) const
{
    if (slot_id >= slot_count()) {
        return make_error(ErrorCode::KeyNotFound, "SlotID out of range");
    }
    const std::size_t pos =
        SlottedPage::HEADER_SIZE + static_cast<std::size_t>(slot_id) * SlottedPage::SLOT_SIZE;
    const uint16_t offset = load_u16(data_, pos);
    const uint16_t raw_len = load_u16(data_, pos + 2);
    if ((raw_len & SlottedPage::SLOT_FLAG_TOMBSTONE) != 0U) {
        return make_error(ErrorCode::KeyNotFound, "Slot is deleted (tombstone)");
    }
    if ((raw_len & SlottedPage::SLOT_FLAG_FORWARDED) != 0U) {
        return make_error(ErrorCode::KeyNotFound, "Slot is forwarded");
    }
    const uint16_t len = raw_len & SlottedPage::SLOT_LENGTH_MASK;
    if (static_cast<std::size_t>(offset) + len > PAGE_SIZE) {
        return make_error(ErrorCode::CorruptPage, "Slot offset/length exceeds page boundary");
    }
    return std::span<const std::byte>(data_.data() + offset, len);
}

} // namespace tinydb::storage
