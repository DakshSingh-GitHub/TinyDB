#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "tinydb/common/config.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"

namespace tinydb::storage {

// Page flags stored in SlottedPage header.
inline constexpr uint16_t PAGE_FLAG_HEAP = 0x0001;
inline constexpr uint16_t PAGE_FLAG_CHECKSUM = 0x0002;
inline constexpr uint16_t PAGE_FLAG_OVERFLOW = 0x0004;

// 4096-byte slotted page view:
//   [0..27]    Header: lsn(8), page_id(4), next_page_id(4), prev_page_id(4),
//                      slot_count(2), free_space_offset(2), flags(2), reserved(2)
//   [28..]     Slot array growing forward (4 bytes per slot: offset u16, length_flags u16)
//   [..4096]   Tuple payloads growing backward from end of page
class SlottedPage {
public:
    static constexpr std::size_t HEADER_SIZE = 28;
    static constexpr std::size_t SLOT_SIZE = 4;
    static constexpr uint16_t SLOT_FLAG_TOMBSTONE = 0x8000U;
    static constexpr uint16_t SLOT_FLAG_FORWARDED = 0x4000U;
    static constexpr uint16_t SLOT_LENGTH_MASK = 0x3FFFU;

    explicit SlottedPage(std::span<std::byte, PAGE_SIZE> page_bytes) noexcept
        : data_(page_bytes)
    {}

    void init(PageID page_id, uint16_t flags = PAGE_FLAG_HEAP) noexcept;

    [[nodiscard]] LSN lsn() const noexcept;
    void set_lsn(LSN value) noexcept;

    [[nodiscard]] PageID page_id() const noexcept;
    void set_page_id(PageID value) noexcept;

    [[nodiscard]] PageID next_page_id() const noexcept;
    void set_next_page_id(PageID value) noexcept;

    [[nodiscard]] PageID prev_page_id() const noexcept;
    void set_prev_page_id(PageID value) noexcept;

    [[nodiscard]] uint16_t slot_count() const noexcept;
    [[nodiscard]] uint16_t free_space_offset() const noexcept;

    [[nodiscard]] uint16_t flags() const noexcept;
    void set_flags(uint16_t value) noexcept;

    // Contiguous free space currently available between slot directory and tuple data.
    [[nodiscard]] std::size_t free_space() const noexcept;

    // Maximum payload size that could fit if a new slot is appended (after optional compaction).
    [[nodiscard]] std::size_t reclaimable_free_space() const noexcept;

    [[nodiscard]] bool is_slot_deleted(SlotID slot_id) const noexcept;
    [[nodiscard]] bool is_slot_forwarded(SlotID slot_id) const noexcept;
    [[nodiscard]] std::optional<RID> forwarded_rid(SlotID slot_id) const noexcept;

    [[nodiscard]] Result<SlotID> insert_tuple(std::span<const std::byte> tuple_bytes);
    [[nodiscard]] Result<void> insert_tuple_at(SlotID slot_id,
                                               std::span<const std::byte> tuple_bytes);
    [[nodiscard]] Result<std::span<const std::byte>> get_tuple(SlotID slot_id) const;
    [[nodiscard]] Result<void> update_tuple(SlotID slot_id,
                                            std::span<const std::byte> tuple_bytes);
    [[nodiscard]] Result<void> mark_forwarded(SlotID slot_id, RID target_rid);
    [[nodiscard]] Result<void> delete_tuple(SlotID slot_id);

    // Compacts live payloads toward the end of the page, preserving all SlotIDs.
    [[nodiscard]] Result<void> compact();

private:
    struct SlotEntry {
        uint16_t offset{0};
        uint16_t raw_length{0};

        [[nodiscard]] bool is_tombstone() const noexcept
        {
            return (raw_length & SLOT_FLAG_TOMBSTONE) != 0U;
        }
        [[nodiscard]] bool is_forwarded() const noexcept
        {
            return (raw_length & SLOT_FLAG_FORWARDED) != 0U;
        }
        [[nodiscard]] uint16_t length() const noexcept { return raw_length & SLOT_LENGTH_MASK; }
    };

    [[nodiscard]] SlotEntry read_slot(SlotID slot_id) const noexcept;
    void write_slot(SlotID slot_id, SlotEntry entry) noexcept;
    void set_slot_count(uint16_t count) noexcept;
    void set_free_space_offset(uint16_t offset) noexcept;

    std::span<std::byte, PAGE_SIZE> data_;
};

// Read-only view over a slotted page.
class ConstSlottedPage {
public:
    explicit ConstSlottedPage(std::span<const std::byte, PAGE_SIZE> page_bytes) noexcept
        : data_(page_bytes)
    {}

    [[nodiscard]] LSN lsn() const noexcept;
    [[nodiscard]] PageID page_id() const noexcept;
    [[nodiscard]] PageID next_page_id() const noexcept;
    [[nodiscard]] PageID prev_page_id() const noexcept;
    [[nodiscard]] uint16_t slot_count() const noexcept;
    [[nodiscard]] uint16_t free_space_offset() const noexcept;
    [[nodiscard]] uint16_t flags() const noexcept;
    [[nodiscard]] std::size_t free_space() const noexcept;

    [[nodiscard]] bool is_slot_deleted(SlotID slot_id) const noexcept;
    [[nodiscard]] bool is_slot_forwarded(SlotID slot_id) const noexcept;
    [[nodiscard]] std::optional<RID> forwarded_rid(SlotID slot_id) const noexcept;
    [[nodiscard]] Result<std::span<const std::byte>> get_tuple(SlotID slot_id) const;

private:
    std::span<const std::byte, PAGE_SIZE> data_;
};

// Universal page LSN helpers (every page type places its 8-byte LSN at offset 0).
[[nodiscard]] LSN read_page_lsn(std::span<const std::byte, PAGE_SIZE> page_bytes) noexcept;
void write_page_lsn(std::span<std::byte, PAGE_SIZE> page_bytes, LSN lsn) noexcept;

// Backward-compatible 16-bit folded IEEE CRC32 checksum helpers (0 = legacy unchecksummed v1 page).
[[nodiscard]] uint16_t compute_page_checksum16(std::span<const std::byte, PAGE_SIZE> page_bytes,
                                               std::size_t checksum_offset) noexcept;
void update_heap_page_checksum(std::span<std::byte, PAGE_SIZE> page_bytes) noexcept;
[[nodiscard]] bool verify_heap_page_checksum(
    std::span<const std::byte, PAGE_SIZE> page_bytes) noexcept;

// Updates checksum for either a Heap page (offset 26) OR a B+Tree page (offset 30)
// right before DiskManager::write_page().
void update_page_checksum_for_io(PageID page_id,
                                 std::span<std::byte, PAGE_SIZE> page_bytes) noexcept;

// Verifies checksum for either a Heap page (offset 26) OR a B+Tree page (offset 30)
// right after DiskManager::read_page(). Returns true for legacy v1 pages (stored == 0)
// and overflow/catalog pages.
[[nodiscard]] bool verify_page_checksum_for_io(
    PageID page_id, std::span<const std::byte, PAGE_SIZE> page_bytes) noexcept;

} // namespace tinydb::storage
