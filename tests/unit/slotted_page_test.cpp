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
    page.compact();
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
    page.compact();
    ConstSlottedPage csp(raw);
    EXPECT_TRUE(csp.is_slot_forwarded(*s0));
    EXPECT_EQ(csp.forwarded_rid(*s0), target);
    EXPECT_FALSE(csp.is_slot_forwarded(*s1));
    EXPECT_EQ(from_bytes(*csp.get_tuple(*s1)), "second-tuple-payload");
}
