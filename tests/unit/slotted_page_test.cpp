#include <array>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "tinydb/common/serializer.hpp"
#include "tinydb/storage/slotted_page.hpp"

using namespace tinydb;
using namespace tinydb::storage;

namespace {

std::vector<std::byte> to_bytes(const std::string& s)
{
    std::vector<std::byte> out(s.size());
    std::memcpy(out.data(), s.data(), s.size());
    return out;
}

std::string from_bytes(std::span<const std::byte> s)
{
    std::string out(s.size(), '\0');
    std::memcpy(out.data(), s.data(), s.size());
    return out;
}

void write_u16_le(std::span<std::byte, PAGE_SIZE> buf, std::size_t off, uint16_t v)
{
    buf[off] = static_cast<std::byte>(v & 0xFFU);
    buf[off + 1] = static_cast<std::byte>((v >> 8U) & 0xFFU);
}

} // namespace

TEST(SlottedPage, InsertReadUpdateDeleteAndCompaction)
{
    std::array<std::byte, PAGE_SIZE> raw{};
    SlottedPage page(raw);
    page.init(7);

    EXPECT_EQ(page.page_id(), 7U);
    EXPECT_EQ(page.slot_count(), 0U);
    EXPECT_EQ(page.free_space(), PAGE_SIZE - SlottedPage::HEADER_SIZE);

    auto s0 = page.insert_tuple(to_bytes("alpha"));
    auto s1 = page.insert_tuple(to_bytes("beta-payload"));
    auto s2 = page.insert_tuple(to_bytes("gamma"));
    ASSERT_TRUE(s0.has_value());
    ASSERT_TRUE(s1.has_value());
    ASSERT_TRUE(s2.has_value());
    EXPECT_EQ(*s0, 0U);
    EXPECT_EQ(*s1, 1U);
    EXPECT_EQ(*s2, 2U);

    EXPECT_EQ(from_bytes(*page.get_tuple(*s0)), "alpha");
    EXPECT_EQ(from_bytes(*page.get_tuple(*s1)), "beta-payload");
    EXPECT_EQ(from_bytes(*page.get_tuple(*s2)), "gamma");

    // In-place shrink update
    ASSERT_TRUE(page.update_tuple(*s1, to_bytes("beta")).has_value());
    EXPECT_EQ(from_bytes(*page.get_tuple(*s1)), "beta");

    // Growing update (relocates within page)
    ASSERT_TRUE(page.update_tuple(*s0, to_bytes("alpha-much-longer-value-here")).has_value());
    EXPECT_EQ(from_bytes(*page.get_tuple(*s0)), "alpha-much-longer-value-here");

    // Delete creates tombstone
    ASSERT_TRUE(page.delete_tuple(*s1).has_value());
    EXPECT_TRUE(page.is_slot_deleted(*s1));
    EXPECT_FALSE(page.get_tuple(*s1).has_value());

    // Compact preserves live slots and reclaims dead space
    const std::size_t before_compact = page.free_space();
    ASSERT_TRUE(page.compact().has_value());
    EXPECT_GT(page.free_space(), before_compact);
    EXPECT_EQ(from_bytes(*page.get_tuple(*s0)), "alpha-much-longer-value-here");
    EXPECT_TRUE(page.is_slot_deleted(*s1));
    EXPECT_EQ(from_bytes(*page.get_tuple(*s2)), "gamma");

    // Revive tombstoned slot via insert_tuple_at (used by WAL undo/redo)
    ASSERT_TRUE(page.insert_tuple_at(*s1, to_bytes("restored")).has_value());
    EXPECT_FALSE(page.is_slot_deleted(*s1));
    EXPECT_EQ(from_bytes(*page.get_tuple(*s1)), "restored");
}

TEST(SlottedPage, PageFullAndCompactionRecovery)
{
    std::array<std::byte, PAGE_SIZE> raw{};
    SlottedPage page(raw);
    page.init(1);

    const auto chunk = to_bytes(std::string(500, 'X'));
    std::vector<SlotID> slots;
    while (true) {
        auto s = page.insert_tuple(chunk);
        if (!s) {
            EXPECT_EQ(s.error().code, ErrorCode::OutOfMemory);
            break;
        }
        slots.push_back(*s);
    }
    ASSERT_GE(slots.size(), 7U);

    // Delete 3 tuples; contiguous free space is still small, but insert_tuple auto-compacts.
    ASSERT_TRUE(page.delete_tuple(slots[0]).has_value());
    ASSERT_TRUE(page.delete_tuple(slots[2]).has_value());
    ASSERT_TRUE(page.delete_tuple(slots[4]).has_value());

    auto big = page.insert_tuple(to_bytes(std::string(1000, 'Y')));
    ASSERT_TRUE(big.has_value());
    EXPECT_EQ(from_bytes(*page.get_tuple(*big)), std::string(1000, 'Y'));
}

TEST(SlottedPage, ForwardingPointerAndCompactionPreservation)
{
    std::array<std::byte, PAGE_SIZE> raw{};
    SlottedPage page(raw);
    page.init(1);

    auto s0 = page.insert_tuple(to_bytes("first-tuple-payload"));
    auto s1 = page.insert_tuple(to_bytes("second-tuple-payload"));
    ASSERT_TRUE(s0.has_value());
    ASSERT_TRUE(s1.has_value());

    const RID target{PageID{9}, SlotID{3}};
    ASSERT_TRUE(page.mark_forwarded(*s0, target).has_value());
    EXPECT_TRUE(page.is_slot_forwarded(*s0));
    EXPECT_FALSE(page.is_slot_deleted(*s0));
    EXPECT_EQ(page.forwarded_rid(*s0), target);

    // Compaction must preserve the forwarding pointer and its target RID.
    ASSERT_TRUE(page.compact().has_value());
    ConstSlottedPage csp(raw);
    EXPECT_TRUE(csp.is_slot_forwarded(*s0));
    EXPECT_EQ(csp.forwarded_rid(*s0), target);
    EXPECT_FALSE(csp.is_slot_forwarded(*s1));
    EXPECT_EQ(from_bytes(*csp.get_tuple(*s1)), "second-tuple-payload");
}

TEST(SlottedPage, CompactRejectsCorruptSlotCount)
{
    std::array<std::byte, PAGE_SIZE> raw{};
    SlottedPage page(raw);
    page.init(1);

    // Max slots that fit in PAGE_SIZE - HEADER_SIZE is (4096 - 28) / 4 = 1017.
    constexpr uint16_t kTooManySlots =
        static_cast<uint16_t>((PAGE_SIZE - SlottedPage::HEADER_SIZE) / SlottedPage::SLOT_SIZE + 1);
    write_u16_le(raw, 20, kTooManySlots); // OFF_SLOT_COUNT = 20

    const auto snapshot = raw;
    auto res = page.compact();
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::CorruptPage);
    EXPECT_EQ(raw, snapshot);
}

TEST(SlottedPage, CompactRejectsSlotExceedingPageBoundary)
{
    std::array<std::byte, PAGE_SIZE> raw{};
    SlottedPage page(raw);
    page.init(1);

    auto s0 = page.insert_tuple(to_bytes("hello"));
    ASSERT_TRUE(s0.has_value());

    // Corrupt slot 0 so offset + length > PAGE_SIZE.
    write_u16_le(raw, SlottedPage::HEADER_SIZE, static_cast<uint16_t>(PAGE_SIZE - 2));
    write_u16_le(raw, SlottedPage::HEADER_SIZE + 2, 10);

    const auto snapshot = raw;
    auto res = page.compact();
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::CorruptPage);
    EXPECT_EQ(raw, snapshot);
}

TEST(SlottedPage, CompactRejectsTotalLiveBytesExceedingAvailableSpace)
{
    std::array<std::byte, PAGE_SIZE> raw{};
    SlottedPage page(raw);
    page.init(1);

    auto s0 = page.insert_tuple(to_bytes("first"));
    auto s1 = page.insert_tuple(to_bytes("second"));
    ASSERT_TRUE(s0.has_value());
    ASSERT_TRUE(s1.has_value());

    // Each slot individually satisfies offset + length <= PAGE_SIZE,
    // but combined live payload (3000 + 3000 = 6000) exceeds PAGE_SIZE - HEADER_SIZE - 2 * SLOT_SIZE.
    write_u16_le(raw, SlottedPage::HEADER_SIZE, 100);
    write_u16_le(raw, SlottedPage::HEADER_SIZE + 2, 3000);
    write_u16_le(raw, SlottedPage::HEADER_SIZE + SlottedPage::SLOT_SIZE, 100);
    write_u16_le(raw, SlottedPage::HEADER_SIZE + SlottedPage::SLOT_SIZE + 2, 3000);

    const auto snapshot = raw;
    auto res = page.compact();
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::CorruptPage);
    EXPECT_EQ(raw, snapshot);
}

TEST(SlottedPage, CompactIgnoresCorruptFieldsOnTombstoneSlot)
{
    std::array<std::byte, PAGE_SIZE> raw{};
    SlottedPage page(raw);
    page.init(1);

    auto s0 = page.insert_tuple(to_bytes("deleted-slot"));
    auto s1 = page.insert_tuple(to_bytes("live-slot"));
    ASSERT_TRUE(s0.has_value());
    ASSERT_TRUE(s1.has_value());
    ASSERT_TRUE(page.delete_tuple(*s0).has_value());

    // Tombstone with out-of-bounds offset/length should be ignored and normalized.
    write_u16_le(raw, SlottedPage::HEADER_SIZE, static_cast<uint16_t>(PAGE_SIZE));
    write_u16_le(raw, SlottedPage::HEADER_SIZE + 2,
                 static_cast<uint16_t>(SlottedPage::SLOT_FLAG_TOMBSTONE | 5000U));

    ASSERT_TRUE(page.compact().has_value());
    EXPECT_TRUE(page.is_slot_deleted(*s0));
    EXPECT_EQ(from_bytes(*page.get_tuple(*s1)), "live-slot");
}
