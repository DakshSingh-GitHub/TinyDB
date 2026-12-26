#include "tinydb/index/bplus_tree.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <unordered_set>

#include "tinydb/common/serializer.hpp"
#include "tinydb/storage/slotted_page.hpp"

namespace tinydb::index {

namespace {

inline constexpr std::size_t kHdrLsn = 0;
inline constexpr std::size_t kHdrPageId = 8;
inline constexpr std::size_t kHdrParentId = 12;
inline constexpr std::size_t kHdrNextId = 16;
inline constexpr std::size_t kHdrPrevId = 20;
inline constexpr std::size_t kHdrFlagsLeaf = 24;
inline constexpr std::size_t kHdrKeyCount = 26;
inline constexpr std::size_t kHdrKeyType = 28;
inline constexpr std::size_t kHdrIsUnique = 29;
inline constexpr std::size_t kHdrChecksum = 30;
inline constexpr std::size_t kBTreeHdrSize = 32;

inline constexpr uint16_t kFlagSlotted = BPlusTree::BTREE_FLAG_SLOTTED;
inline constexpr uint16_t kFlagPackedFixed = BPlusTree::BTREE_FLAG_PACKED_FIXED;
inline constexpr std::size_t kPackedLeafEntry = BPlusTree::PACKED_LEAF_ENTRY_SIZE;
inline constexpr std::size_t kPackedInternalEntry = BPlusTree::PACKED_INTERNAL_ENTRY_SIZE;
inline constexpr std::size_t kSlottedFreeEndOff = 32;
inline constexpr std::size_t kSlottedFragOff = 34;
inline constexpr std::size_t kSlottedLeafDirOff = 36;
inline constexpr std::size_t kSlottedIntLeftChildOff = 36;
inline constexpr std::size_t kSlottedIntDirOff = 40;
inline constexpr std::size_t kPackedIntLeftChildOff = 32;
inline constexpr std::size_t kPackedIntEntriesOff = 36;
inline constexpr std::size_t kMaxTreeDepth = 64;

inline uint16_t raw_u16(const std::byte* p) noexcept
{
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) {
        v = std::byteswap(v);
    }
    return v;
}

inline uint32_t raw_u32(const std::byte* p) noexcept
{
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) {
        v = std::byteswap(v);
    }
    return v;
}

inline uint64_t raw_u64(const std::byte* p) noexcept
{
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) {
        v = std::byteswap(v);
    }
    return v;
}

inline void put_u16(std::byte* p, uint16_t v) noexcept
{
    if constexpr (std::endian::native == std::endian::big) {
        v = std::byteswap(v);
    }
    std::memcpy(p, &v, sizeof(v));
}

inline void put_u32(std::byte* p, uint32_t v) noexcept
{
    if constexpr (std::endian::native == std::endian::big) {
        v = std::byteswap(v);
    }
    std::memcpy(p, &v, sizeof(v));
}

inline void put_u64(std::byte* p, uint64_t v) noexcept
{
    if constexpr (std::endian::native == std::endian::big) {
        v = std::byteswap(v);
    }
    std::memcpy(p, &v, sizeof(v));
}

inline RID raw_rid(const std::byte* p) noexcept
{
    return RID{raw_u32(p), raw_u16(p + 4)};
}

inline void put_rid(std::byte* p, RID rid) noexcept
{
    put_u32(p, rid.page_id);
    put_u16(p + 4, rid.slot_id);
}

inline int compare_rids(RID a, RID b) noexcept
{
    if (a.page_id != b.page_id) {
        return a.page_id < b.page_id ? -1 : 1;
    }
    if (a.slot_id != b.slot_id) {
        return a.slot_id < b.slot_id ? -1 : 1;
    }
    return 0;
}

inline bool is_fixed_key_type(DataType t) noexcept
{
    return t == DataType::INT64 || t == DataType::DOUBLE || t == DataType::TIMESTAMP ||
           t == DataType::DATE || t == DataType::BOOL;
}

inline bool encode_fixed_key8(const Value& v, DataType ktype, uint64_t& out) noexcept
{
    if (value_type(v) != ktype) {
        return false;
    }
    switch (ktype) {
    case DataType::INT64:
        out = static_cast<uint64_t>(std::get<int64_t>(v));
        return true;
    case DataType::DOUBLE:
        out = std::bit_cast<uint64_t>(std::get<double>(v));
        return true;
    case DataType::TIMESTAMP:
        out = static_cast<uint64_t>(std::get<TimestampValue>(v).micros_since_epoch);
        return true;
    case DataType::DATE:
        out = static_cast<uint64_t>(static_cast<int64_t>(std::get<DateValue>(v).days_since_epoch));
        return true;
    case DataType::BOOL:
        out = std::get<bool>(v) ? 1ULL : 0ULL;
        return true;
    default:
        return false;
    }
}

inline Value decode_fixed_key8(uint64_t raw, DataType ktype)
{
    switch (ktype) {
    case DataType::INT64:
        return Value{static_cast<int64_t>(raw)};
    case DataType::DOUBLE:
        return Value{std::bit_cast<double>(raw)};
    case DataType::TIMESTAMP:
        return Value{TimestampValue{static_cast<int64_t>(raw)}};
    case DataType::DATE:
        return Value{DateValue{static_cast<int32_t>(static_cast<int64_t>(raw))}};
    case DataType::BOOL:
        return Value{raw != 0ULL};
    default:
        return Value{std::monostate{}};
    }
}

inline int compare_doubles_fast(double a, double b) noexcept
{
    const bool an = (a != a);
    const bool bn = (b != b);
    if (an && bn) return 0;
    if (an) return 1;
    if (bn) return -1;
    return (a < b) ? -1 : (a > b ? 1 : 0);
}

// Compares a packed 8-byte key against target Value with zero allocations.
inline int compare_packed_key_with_value(uint64_t raw, DataType ktype, const Value& target) noexcept
{
    const DataType rt = value_type(target);
    if (rt == DataType::NULL_TYPE) {
        return 1; // non-null > NULL
    }
    if (ktype == DataType::INT64 && rt == DataType::INT64) {
        const auto a = static_cast<int64_t>(raw);
        const auto b = std::get<int64_t>(target);
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    if (ktype == DataType::DOUBLE && rt == DataType::DOUBLE) {
        return compare_doubles_fast(std::bit_cast<double>(raw), std::get<double>(target));
    }
    if (ktype == DataType::TIMESTAMP && rt == DataType::TIMESTAMP) {
        const auto a = static_cast<int64_t>(raw);
        const auto b = std::get<TimestampValue>(target).micros_since_epoch;
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    if (ktype == DataType::DATE && rt == DataType::DATE) {
        const auto a = static_cast<int32_t>(static_cast<int64_t>(raw));
        const auto b = std::get<DateValue>(target).days_since_epoch;
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    if (ktype == DataType::BOOL && rt == DataType::BOOL) {
        const bool a = (raw != 0ULL);
        const bool b = std::get<bool>(target);
        return (a == b) ? 0 : (a ? 1 : -1);
    }
    return compare_keys(decode_fixed_key8(raw, ktype), target);
}

// Zero-allocation comparison between serialized Value bytes and target Value.
inline int compare_encoded_key_with_value(std::span<const std::byte> enc,
                                          const Value& target) noexcept
{
    if (enc.empty()) {
        return -1;
    }
    const auto lt = static_cast<DataType>(static_cast<uint8_t>(enc[0]));
    const DataType rt = value_type(target);
    if (lt == DataType::NULL_TYPE && rt == DataType::NULL_TYPE) return 0;
    if (lt == DataType::NULL_TYPE) return -1;
    if (rt == DataType::NULL_TYPE) return 1;

    if (lt == DataType::INT64 && rt == DataType::INT64 && enc.size() >= 9) {
        const auto a = static_cast<int64_t>(raw_u64(enc.data() + 1));
        const auto b = std::get<int64_t>(target);
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    if (lt == DataType::DOUBLE && rt == DataType::DOUBLE && enc.size() >= 9) {
        return compare_doubles_fast(std::bit_cast<double>(raw_u64(enc.data() + 1)),
                                    std::get<double>(target));
    }
    if (lt == DataType::VARCHAR && rt == DataType::VARCHAR && enc.size() >= 5) {
        const uint32_t len = raw_u32(enc.data() + 1);
        if (enc.size() >= 5 + len) {
            const std::string_view sv(reinterpret_cast<const char*>(enc.data() + 5), len);
            const int cmp = sv.compare(std::get<std::string>(target));
            return (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
        }
    }
    if (lt == DataType::JSON && rt == DataType::JSON && enc.size() >= 5) {
        const uint32_t len = raw_u32(enc.data() + 1);
        if (enc.size() >= 5 + len) {
            const std::string_view sv(reinterpret_cast<const char*>(enc.data() + 5), len);
            const int cmp = sv.compare(std::get<JsonValue>(target).json);
            return (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
        }
    }
    if (lt == DataType::TIMESTAMP && rt == DataType::TIMESTAMP && enc.size() >= 9) {
        const auto a = static_cast<int64_t>(raw_u64(enc.data() + 1));
        const auto b = std::get<TimestampValue>(target).micros_since_epoch;
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    if (lt == DataType::DATE && rt == DataType::DATE && enc.size() >= 5) {
        const auto a = static_cast<int32_t>(raw_u32(enc.data() + 1));
        const auto b = std::get<DateValue>(target).days_since_epoch;
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    if (lt == DataType::BOOL && rt == DataType::BOOL && enc.size() >= 2) {
        const bool a = (static_cast<uint8_t>(enc[1]) != 0U);
        const bool b = std::get<bool>(target);
        return (a == b) ? 0 : (a ? 1 : -1);
    }
    if (lt == DataType::BLOB && rt == DataType::BLOB && enc.size() >= 5) {
        const uint32_t len = raw_u32(enc.data() + 1);
        if (enc.size() >= 5 + len) {
            const auto& bvec = std::get<BlobValue>(target).data;
            const std::size_t min_len = std::min<std::size_t>(len, bvec.size());
            if (min_len > 0) {
                const int cmp = std::memcmp(enc.data() + 5, bvec.data(), min_len);
                if (cmp != 0) return cmp < 0 ? -1 : 1;
            }
            if (len < bvec.size()) return -1;
            if (len > bvec.size()) return 1;
            return 0;
        }
    }
    if (lt == DataType::UUID && rt == DataType::UUID && enc.size() >= 17) {
        const auto& bvec = std::get<UuidValue>(target).bytes;
        const int cmp = std::memcmp(enc.data() + 1, bvec.data(), 16);
        return (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
    }
    BinaryReader r(enc);
    auto v = r.read_value();
    if (!v) return -1;
    return compare_keys(*v, target);
}

inline Result<void> validate_raw_header(PageID expected_pid,
                                        std::span<const std::byte, PAGE_SIZE> page,
                                        uint16_t& out_flags, uint16_t& out_key_count,
                                        DataType& out_ktype, bool& out_is_leaf) noexcept
{
    const uint32_t stored_pid = raw_u32(page.data() + kHdrPageId);
    if (stored_pid != expected_pid) {
        return make_error(ErrorCode::CorruptPage, "B+ Tree node page ID mismatch");
    }
    const uint16_t flags_leaf = raw_u16(page.data() + kHdrFlagsLeaf);
    const uint16_t leaf_byte = flags_leaf & 0x00FFU;
    if (leaf_byte > 1U) {
        return make_error(ErrorCode::CorruptPage, "Invalid B+ Tree node is_leaf flag");
    }
    const uint16_t mode = flags_leaf & 0xFF00U;
    if (mode != 0U && mode != kFlagSlotted && mode != kFlagPackedFixed) {
        return make_error(ErrorCode::CorruptPage, "Invalid B+ Tree node layout flags");
    }
    const uint16_t kc = raw_u16(page.data() + kHdrKeyCount);
    const auto kt = static_cast<uint8_t>(page[kHdrKeyType]);
    if (kt > static_cast<uint8_t>(DataType::UUID)) {
        return make_error(ErrorCode::CorruptPage, "Invalid B+ Tree node key_type");
    }
    const bool is_leaf = (leaf_byte != 0U);
    if (mode == kFlagPackedFixed) {
        const std::size_t max_e = is_leaf
                                      ? ((PAGE_SIZE - kBTreeHdrSize) / kPackedLeafEntry)
                                      : ((PAGE_SIZE - kPackedIntEntriesOff) / kPackedInternalEntry);
        if (kc > max_e) {
            return make_error(ErrorCode::CorruptPage,
                              "B+ Tree packed node key_count exceeds PAGE_SIZE bounds");
        }
    } else if (mode == kFlagSlotted) {
        const std::size_t dir_off = is_leaf ? kSlottedLeafDirOff : kSlottedIntDirOff;
        const std::size_t free_end = raw_u16(page.data() + kSlottedFreeEndOff);
        if (free_end > PAGE_SIZE || dir_off + static_cast<std::size_t>(kc) * 4 > free_end) {
            return make_error(ErrorCode::CorruptPage,
                              "B+ Tree slotted node directory exceeds page bounds");
        }
    } else {
        constexpr std::size_t kMinEntryBytes = 7;
        const std::size_t max_entries =
            is_leaf ? (BPlusTree::MAX_PAYLOAD_BYTES / kMinEntryBytes)
                    : ((BPlusTree::MAX_PAYLOAD_BYTES - sizeof(PageID)) /
                       (kMinEntryBytes + sizeof(PageID)));
        if (static_cast<std::size_t>(kc) > max_entries) {
            return make_error(ErrorCode::CorruptPage,
                              "B+ Tree node key_count exceeds PAGE_SIZE bounds");
        }
    }
    out_flags = mode;
    out_key_count = kc;
    out_ktype = static_cast<DataType>(kt);
    out_is_leaf = is_leaf;
    return {};
}

inline int raw_leaf_compare_key_at(std::span<const std::byte, PAGE_SIZE> page, uint16_t mode,
                                   DataType ktype, uint16_t idx, const Value& target) noexcept
{
    if (mode == kFlagPackedFixed) {
        const std::byte* entry = page.data() + kBTreeHdrSize + idx * kPackedLeafEntry;
        return compare_packed_key_with_value(raw_u64(entry), ktype, target);
    }
    const std::byte* slot = page.data() + kSlottedLeafDirOff + idx * 4;
    const uint16_t off = raw_u16(slot);
    const uint16_t len = raw_u16(slot + 2);
    if (len < 6 || static_cast<std::size_t>(off) + len > PAGE_SIZE) {
        return -1;
    }
    return compare_encoded_key_with_value(
        std::span<const std::byte>(page.data() + off, static_cast<std::size_t>(len - 6)), target);
}

inline int raw_leaf_compare_composite_at(std::span<const std::byte, PAGE_SIZE> page, uint16_t mode,
                                         DataType ktype, uint16_t idx, const Value& tk,
                                         RID trid) noexcept
{
    if (mode == kFlagPackedFixed) {
        const std::byte* entry = page.data() + kBTreeHdrSize + idx * kPackedLeafEntry;
        const int kc = compare_packed_key_with_value(raw_u64(entry), ktype, tk);
        if (kc != 0) return kc;
        return compare_rids(raw_rid(entry + 8), trid);
    }
    const std::byte* slot = page.data() + kSlottedLeafDirOff + idx * 4;
    const uint16_t off = raw_u16(slot);
    const uint16_t len = raw_u16(slot + 2);
    if (len < 6 || static_cast<std::size_t>(off) + len > PAGE_SIZE) {
        return -1;
    }
    const int kc = compare_encoded_key_with_value(
        std::span<const std::byte>(page.data() + off, static_cast<std::size_t>(len - 6)), tk);
    if (kc != 0) return kc;
    return compare_rids(raw_rid(page.data() + off + len - 6), trid);
}

inline RID raw_leaf_rid_at(std::span<const std::byte, PAGE_SIZE> page, uint16_t mode,
                           uint16_t idx) noexcept
{
    if (mode == kFlagPackedFixed) {
        const std::byte* entry = page.data() + kBTreeHdrSize + idx * kPackedLeafEntry;
        return raw_rid(entry + 8);
    }
    const std::byte* slot = page.data() + kSlottedLeafDirOff + idx * 4;
    const uint16_t off = raw_u16(slot);
    const uint16_t len = raw_u16(slot + 2);
    return raw_rid(page.data() + off + len - 6);
}

inline Result<IndexEntry> raw_leaf_decode_at(std::span<const std::byte, PAGE_SIZE> page,
                                             uint16_t mode, DataType ktype, uint16_t idx)
{
    if (mode == kFlagPackedFixed) {
        const std::byte* entry = page.data() + kBTreeHdrSize + idx * kPackedLeafEntry;
        return IndexEntry{decode_fixed_key8(raw_u64(entry), ktype), raw_rid(entry + 8)};
    }
    const std::byte* slot = page.data() + kSlottedLeafDirOff + idx * 4;
    const uint16_t off = raw_u16(slot);
    const uint16_t len = raw_u16(slot + 2);
    if (len < 6 || static_cast<std::size_t>(off) + len > PAGE_SIZE) {
        return make_error(ErrorCode::CorruptPage, "Slotted B+ Tree leaf entry out of bounds");
    }
    BinaryReader r(std::span<const std::byte>(page.data() + off, len));
    auto k = r.read_value();
    auto rid = r.read_rid();
    if (!k || !rid) {
        return make_error(ErrorCode::CorruptPage, "Corrupt slotted B+ Tree leaf entry");
    }
    return IndexEntry{std::move(*k), *rid};
}

inline uint16_t raw_leaf_lower_bound_key(std::span<const std::byte, PAGE_SIZE> page, uint16_t mode,
                                         DataType ktype, uint16_t kc, const Value& key) noexcept
{
    uint16_t lo = 0;
    uint16_t hi = kc;
    while (lo < hi) {
        const auto mid = static_cast<uint16_t>(lo + (hi - lo) / 2U);
        if (raw_leaf_compare_key_at(page, mode, ktype, mid, key) < 0) {
            lo = static_cast<uint16_t>(mid + 1U);
        } else {
            hi = mid;
        }
    }
    return lo;
}

inline uint16_t raw_leaf_lower_bound_composite(std::span<const std::byte, PAGE_SIZE> page,
                                               uint16_t mode, DataType ktype, uint16_t kc,
                                               const Value& tk, RID trid) noexcept
{
    uint16_t lo = 0;
    uint16_t hi = kc;
    while (lo < hi) {
        const auto mid = static_cast<uint16_t>(lo + (hi - lo) / 2U);
        if (raw_leaf_compare_composite_at(page, mode, ktype, mid, tk, trid) < 0) {
            lo = static_cast<uint16_t>(mid + 1U);
        } else {
            hi = mid;
        }
    }
    return lo;
}

inline Result<PageID> raw_internal_find_child(std::span<const std::byte, PAGE_SIZE> page,
                                              uint16_t mode, DataType ktype, uint16_t kc,
                                              const Value& tk, RID trid) noexcept
{
    if (mode == kFlagPackedFixed) {
        uint16_t lo = 0;
        uint16_t hi = kc;
        while (lo < hi) {
            const auto mid = static_cast<uint16_t>(lo + (hi - lo) / 2U);
            const std::byte* entry = page.data() + kPackedIntEntriesOff + mid * kPackedInternalEntry;
            int cmp = compare_packed_key_with_value(raw_u64(entry), ktype, tk);
            if (cmp == 0) cmp = compare_rids(raw_rid(entry + 8), trid);
            if (cmp <= 0) {
                lo = static_cast<uint16_t>(mid + 1U);
            } else {
                hi = mid;
            }
        }
        if (lo == 0) {
            return raw_u32(page.data() + kPackedIntLeftChildOff);
        }
        return raw_u32(page.data() + kPackedIntEntriesOff + (lo - 1U) * kPackedInternalEntry + 14);
    }
    // Slotted internal node
    uint16_t lo = 0;
    uint16_t hi = kc;
    while (lo < hi) {
        const auto mid = static_cast<uint16_t>(lo + (hi - lo) / 2U);
        const std::byte* slot = page.data() + kSlottedIntDirOff + mid * 4;
        const uint16_t off = raw_u16(slot);
        const uint16_t len = raw_u16(slot + 2);
        if (len < 10 || static_cast<std::size_t>(off) + len > PAGE_SIZE) {
            return make_error(ErrorCode::CorruptPage, "Slotted internal entry out of bounds");
        }
        int cmp = compare_encoded_key_with_value(
            std::span<const std::byte>(page.data() + off, static_cast<std::size_t>(len - 10)), tk);
        if (cmp == 0) cmp = compare_rids(raw_rid(page.data() + off + len - 10), trid);
        if (cmp <= 0) {
            lo = static_cast<uint16_t>(mid + 1U);
        } else {
            hi = mid;
        }
    }
    if (lo == 0) {
        return raw_u32(page.data() + kSlottedIntLeftChildOff);
    }
    const std::byte* slot = page.data() + kSlottedIntDirOff + (lo - 1U) * 4;
    const uint16_t off = raw_u16(slot);
    const uint16_t len = raw_u16(slot + 2);
    if (len < 10 || static_cast<std::size_t>(off) + len > PAGE_SIZE) {
        return make_error(ErrorCode::CorruptPage, "Slotted internal child out of bounds");
    }
    return raw_u32(page.data() + off + len - 4);
}

inline Result<PageID> raw_internal_edge_child(std::span<const std::byte, PAGE_SIZE> page,
                                              uint16_t mode, uint16_t kc, bool rightmost) noexcept
{
    if (mode == kFlagPackedFixed) {
        if (!rightmost || kc == 0) {
            return raw_u32(page.data() + kPackedIntLeftChildOff);
        }
        return raw_u32(page.data() + kPackedIntEntriesOff + (kc - 1U) * kPackedInternalEntry + 14);
    }
    if (!rightmost || kc == 0) {
        return raw_u32(page.data() + kSlottedIntLeftChildOff);
    }
    const std::byte* slot = page.data() + kSlottedIntDirOff + (kc - 1U) * 4;
    const uint16_t off = raw_u16(slot);
    const uint16_t len = raw_u16(slot + 2);
    if (len < 10 || static_cast<std::size_t>(off) + len > PAGE_SIZE) {
        return make_error(ErrorCode::CorruptPage, "Slotted internal child out of bounds");
    }
    return raw_u32(page.data() + off + len - 4);
}

inline void slotted_compact_page(std::span<std::byte, PAGE_SIZE> page, bool is_leaf,
                                 uint16_t kc) noexcept
{
    const std::size_t dir_off = is_leaf ? kSlottedLeafDirOff : kSlottedIntDirOff;
    std::array<std::byte, PAGE_SIZE> tmp{};
    std::memcpy(tmp.data(), page.data(), dir_off + static_cast<std::size_t>(kc) * 4);
    uint16_t write_end = static_cast<uint16_t>(PAGE_SIZE);
    for (uint16_t i = 0; i < kc; ++i) {
        std::byte* slot = tmp.data() + dir_off + i * 4;
        const uint16_t off = raw_u16(slot);
        const uint16_t len = raw_u16(slot + 2);
        write_end = static_cast<uint16_t>(write_end - len);
        std::memcpy(tmp.data() + write_end, page.data() + off, len);
        put_u16(slot, write_end);
    }
    put_u16(tmp.data() + kSlottedFreeEndOff, write_end);
    put_u16(tmp.data() + kSlottedFragOff, 0U);
    std::memcpy(page.data(), tmp.data(), PAGE_SIZE);
}

inline bool slotted_leaf_has_space(std::span<const std::byte, PAGE_SIZE> page, uint16_t kc,
                                   std::size_t payload_len) noexcept
{
    const std::size_t dir_end = kSlottedLeafDirOff + static_cast<std::size_t>(kc) * 4;
    const std::size_t free_end = raw_u16(page.data() + kSlottedFreeEndOff);
    const std::size_t frag = raw_u16(page.data() + kSlottedFragOff);
    const std::size_t need = 4 + payload_len;
    if (free_end >= dir_end + need) {
        return true;
    }
    const std::size_t gap = free_end > dir_end ? (free_end - dir_end) : 0;
    return gap + frag >= need;
}

inline Result<void> slotted_leaf_insert_at(std::span<std::byte, PAGE_SIZE> page, uint16_t& kc,
                                           uint16_t pos, std::span<const std::byte> payload)
{
    const std::size_t dir_end = kSlottedLeafDirOff + static_cast<std::size_t>(kc) * 4;
    std::size_t free_end = raw_u16(page.data() + kSlottedFreeEndOff);
    const std::size_t need = 4 + payload.size();
    if (free_end < dir_end + need) {
        slotted_compact_page(page, true, kc);
        free_end = raw_u16(page.data() + kSlottedFreeEndOff);
        if (free_end < dir_end + need) {
            return make_error(ErrorCode::OutOfMemory, "Slotted B+ Tree leaf out of space");
        }
    }
    const auto new_off = static_cast<uint16_t>(free_end - payload.size());
    std::memcpy(page.data() + new_off, payload.data(), payload.size());
    put_u16(page.data() + kSlottedFreeEndOff, new_off);

    if (pos < kc) {
        std::byte* src = page.data() + kSlottedLeafDirOff + pos * 4;
        std::memmove(src + 4, src, static_cast<std::size_t>(kc - pos) * 4);
    }
    std::byte* slot = page.data() + kSlottedLeafDirOff + pos * 4;
    put_u16(slot, new_off);
    put_u16(slot + 2, static_cast<uint16_t>(payload.size()));
    kc = static_cast<uint16_t>(kc + 1U);
    put_u16(page.data() + kHdrKeyCount, kc);
    return {};
}

inline void slotted_leaf_delete_at(std::span<std::byte, PAGE_SIZE> page, uint16_t& kc,
                                   uint16_t pos) noexcept
{
    std::byte* slot = page.data() + kSlottedLeafDirOff + pos * 4;
    const uint16_t len = raw_u16(slot + 2);
    const auto frag = static_cast<uint16_t>(raw_u16(page.data() + kSlottedFragOff) + len);
    put_u16(page.data() + kSlottedFragOff, frag);
    if (pos + 1U < kc) {
        std::memmove(slot, slot + 4, static_cast<std::size_t>(kc - pos - 1U) * 4);
    }
    kc = static_cast<uint16_t>(kc - 1U);
    put_u16(page.data() + kHdrKeyCount, kc);
}

inline Result<void> log_physiological_entry(transaction::TransactionManager* txn_manager,
                                            transaction::Transaction* txn, PageID page_id,
                                            storage::WritePageGuard& guard, bool is_insert,
                                            const Value& key, RID rid)
{
    if (txn == nullptr || txn_manager == nullptr) {
        return {};
    }
    const std::size_t need = serialized_value_size(key) + 6;
    std::array<std::byte, 256> stack_buf{};
    std::vector<std::byte> heap_buf;
    std::span<std::byte> entry_span;
    if (need <= stack_buf.size()) {
        entry_span = std::span<std::byte>(stack_buf.data(), need);
    } else {
        heap_buf.resize(need);
        entry_span = heap_buf;
    }
    BinaryWriter ew(entry_span);
    if (auto r = ew.write_value(key); !r) return r;
    if (auto r = ew.write_rid(rid); !r) return r;

    auto lsn = is_insert ? txn_manager->log_btree_insert(*txn, page_id, entry_span)
                         : txn_manager->log_btree_delete(*txn, page_id, entry_span);
    if (!lsn) {
        return std::unexpected(lsn.error());
    }
    storage::write_page_lsn(guard.data(), *lsn);
    return {};
}

inline bool raw_leaf_is_safe_for_remove(std::span<const std::byte, PAGE_SIZE> page, uint16_t mode,
                                        uint16_t kc, std::size_t max_order) noexcept
{
    const PageID parent_id = raw_u32(page.data() + kHdrParentId);
    if (parent_id == INVALID_PAGE_ID) {
        return true; // Root leaf never underflows
    }
    if (max_order > 0) {
        const std::size_t min_keys = std::max<std::size_t>(1, max_order / 2);
        return kc > min_keys;
    }
    if (kc <= 4) {
        return false;
    }
    if (mode == kFlagPackedFixed) {
        const std::size_t used = static_cast<std::size_t>(kc - 1U) * kPackedLeafEntry;
        return used >= BPlusTree::MAX_PAYLOAD_BYTES / 4;
    }
    const std::size_t free_end = raw_u16(page.data() + kSlottedFreeEndOff);
    const std::size_t frag = raw_u16(page.data() + kSlottedFragOff);
    const std::size_t live_approx =
        (PAGE_SIZE > free_end ? PAGE_SIZE - free_end : 0) + kc * 4 - frag;
    return live_approx > BPlusTree::MAX_PAYLOAD_BYTES / 3;
}

} // namespace

// ---- Helpers ----

int BPlusTree::compare_composite(const CompositeKey& a, const CompositeKey& b) noexcept
{
    const int kcmp = compare_keys(a.key, b.key);
    if (kcmp != 0) {
        return kcmp;
    }
    if (a.rid.page_id < b.rid.page_id) {
        return -1;
    }
    if (a.rid.page_id > b.rid.page_id) {
        return 1;
    }
    if (a.rid.slot_id < b.rid.slot_id) {
        return -1;
    }
    if (a.rid.slot_id > b.rid.slot_id) {
        return 1;
    }
    return 0;
}

std::size_t BPlusTree::node_payload_size(const Node& node) noexcept
{
    if (is_fixed_key_type(node.key_type)) {
        bool all_match = true;
        if (node.is_leaf) {
            for (const auto& e : node.leaf_entries) {
                if (value_type(e.key) != node.key_type) {
                    all_match = false;
                    break;
                }
            }
            if (all_match) {
                return node.leaf_entries.size() * kPackedLeafEntry;
            }
        } else {
            for (const auto& ck : node.internal_keys) {
                if (value_type(ck.key) != node.key_type) {
                    all_match = false;
                    break;
                }
            }
            if (all_match) {
                return 4 + node.internal_keys.size() * kPackedInternalEntry;
            }
        }
    }
    // Slotted variable-width layout overhead: 4B header (free_end, frag) + 4B/slot
    std::size_t size = SLOTTED_HEADER_EXTRA;
    if (node.is_leaf) {
        for (const auto& entry : node.leaf_entries) {
            size += SLOTTED_SLOT_SIZE + serialized_value_size(entry.key) + 6;
        }
    } else {
        size += 4; // leftmost child
        for (const auto& ck : node.internal_keys) {
            size += SLOTTED_SLOT_SIZE + serialized_value_size(ck.key) + 6 + 4;
        }
    }
    return size;
}

bool BPlusTree::node_overflows(const Node& node) const noexcept
{
    const std::size_t count = node.is_leaf ? node.leaf_entries.size() : node.internal_keys.size();
    if (max_order_ > 0 && count > max_order_) {
        return true;
    }
    return node_payload_size(node) > MAX_PAYLOAD_BYTES;
}

bool BPlusTree::node_underflows(const Node& node) const noexcept
{
    if (node.parent_page_id == INVALID_PAGE_ID) {
        return false; // Root never underflows in the standard sense.
    }
    const std::size_t count = node.is_leaf ? node.leaf_entries.size() : node.internal_keys.size();
    if (max_order_ > 0) {
        const std::size_t min_keys = std::max<std::size_t>(1, max_order_ / 2);
        return count < min_keys;
    }
    return count == 0 || (node_payload_size(node) < MAX_PAYLOAD_BYTES / 4 && count < 4);
}

bool BPlusTree::can_borrow_from(const Node& sibling) const noexcept
{
    const std::size_t count =
        sibling.is_leaf ? sibling.leaf_entries.size() : sibling.internal_keys.size();
    if (max_order_ > 0) {
        const std::size_t min_keys = std::max<std::size_t>(1, max_order_ / 2);
        return count > min_keys;
    }
    return count > 1 && node_payload_size(sibling) > MAX_PAYLOAD_BYTES / 3;
}

bool BPlusTree::can_merge(const Node& left, const Node& right,
                          const CompositeKey* pull_down_key) const noexcept
{
    if (left.is_leaf) {
        const std::size_t combined_count = left.leaf_entries.size() + right.leaf_entries.size();
        if (max_order_ > 0 && combined_count > max_order_) {
            return false;
        }
        return node_payload_size(left) + node_payload_size(right) <= MAX_PAYLOAD_BYTES;
    }
    const std::size_t combined_count =
        left.internal_keys.size() + right.internal_keys.size() + 1;
    if (max_order_ > 0 && combined_count > max_order_) {
        return false;
    }
    const std::size_t pull_bytes =
        pull_down_key != nullptr ? (serialized_value_size(pull_down_key->key) + 6) : 0;
    return node_payload_size(left) + node_payload_size(right) + pull_bytes <= MAX_PAYLOAD_BYTES;
}

bool BPlusTree::is_safe_for_insert(const Node& node, std::size_t extra_bytes) const noexcept
{
    const std::size_t count = node.is_leaf ? node.leaf_entries.size() : node.internal_keys.size();
    if (max_order_ > 0 && count + 1 > max_order_) {
        return false;
    }
    return node_payload_size(node) + extra_bytes <= MAX_PAYLOAD_BYTES;
}

bool BPlusTree::is_safe_for_remove(const Node& node) const noexcept
{
    if (node.parent_page_id == INVALID_PAGE_ID) {
        if (node.is_leaf) {
            return true;
        }
        return node.internal_keys.size() > 1;
    }
    const std::size_t count = node.is_leaf ? node.leaf_entries.size() : node.internal_keys.size();
    if (max_order_ > 0) {
        const std::size_t min_keys = std::max<std::size_t>(1, max_order_ / 2);
        return count > min_keys;
    }
    return count > 1 && node_payload_size(node) > MAX_PAYLOAD_BYTES / 3;
}

// ---- Construction ----

BPlusTree::BPlusTree(storage::BufferPool* buffer_pool, PageID root_page_id, DataType key_type,
                     bool unique, transaction::TransactionManager* txn_manager,
                     RootChangeCallback on_root_change, std::size_t max_order,
                     std::shared_ptr<std::shared_mutex> shared_latch)
    : buffer_pool_(buffer_pool)
    , root_page_id_(root_page_id)
    , key_type_(key_type)
    , unique_(unique)
    , txn_manager_(txn_manager)
    , on_root_change_(std::move(on_root_change))
    , max_order_(max_order)
    , tree_latch_(shared_latch ? std::move(shared_latch) : std::make_shared<std::shared_mutex>())
{}

Result<BPlusTree> BPlusTree::create(storage::BufferPool* buffer_pool, DataType key_type,
                                    bool unique, transaction::TransactionManager* txn_manager,
                                    transaction::Transaction* txn,
                                    RootChangeCallback on_root_change, std::size_t max_order,
                                    std::shared_ptr<std::shared_mutex> shared_latch)
{
    BPlusTree tree(buffer_pool, INVALID_PAGE_ID, key_type, unique, txn_manager,
                   std::move(on_root_change), max_order, std::move(shared_latch));
    auto root = tree.allocate_node(true, txn);
    if (!root) {
        return std::unexpected(root.error());
    }
    tree.root_page_id_ = root->page_id;
    return tree;
}

// ---- Page Serialization ----

Result<BPlusTree::Node> BPlusTree::parse_node(
    PageID page_id, std::span<const std::byte, PAGE_SIZE> page_bytes) const
{
    uint16_t mode = 0;
    uint16_t key_count = 0;
    DataType ktype = DataType::INT64;
    bool is_leaf = false;
    if (auto v = validate_raw_header(page_id, page_bytes, mode, key_count, ktype, is_leaf); !v) {
        return std::unexpected(v.error());
    }

    Node node{};
    node.page_id = page_id;
    node.parent_page_id = raw_u32(page_bytes.data() + kHdrParentId);
    node.next_page_id = raw_u32(page_bytes.data() + kHdrNextId);
    node.prev_page_id = raw_u32(page_bytes.data() + kHdrPrevId);
    node.is_leaf = is_leaf;
    node.key_type = ktype;
    node.is_unique = (static_cast<uint8_t>(page_bytes[kHdrIsUnique]) != 0U);

    if (mode == kFlagPackedFixed) {
        if (node.is_leaf) {
            node.leaf_entries.reserve(key_count);
            for (uint16_t i = 0; i < key_count; ++i) {
                const std::byte* entry = page_bytes.data() + kBTreeHdrSize + i * kPackedLeafEntry;
                node.leaf_entries.push_back(
                    IndexEntry{decode_fixed_key8(raw_u64(entry), ktype), raw_rid(entry + 8)});
            }
        } else {
            node.internal_keys.reserve(key_count);
            node.children.reserve(static_cast<std::size_t>(key_count) + 1U);
            node.children.push_back(raw_u32(page_bytes.data() + kPackedIntLeftChildOff));
            for (uint16_t i = 0; i < key_count; ++i) {
                const std::byte* entry =
                    page_bytes.data() + kPackedIntEntriesOff + i * kPackedInternalEntry;
                node.internal_keys.push_back(
                    CompositeKey{decode_fixed_key8(raw_u64(entry), ktype), raw_rid(entry + 8)});
                node.children.push_back(raw_u32(entry + 14));
            }
        }
        return node;
    }

    if (mode == kFlagSlotted) {
        if (node.is_leaf) {
            node.leaf_entries.reserve(key_count);
            for (uint16_t i = 0; i < key_count; ++i) {
                auto e = raw_leaf_decode_at(page_bytes, mode, ktype, i);
                if (!e) return std::unexpected(e.error());
                node.leaf_entries.push_back(std::move(*e));
            }
        } else {
            node.internal_keys.reserve(key_count);
            node.children.reserve(static_cast<std::size_t>(key_count) + 1U);
            node.children.push_back(raw_u32(page_bytes.data() + kSlottedIntLeftChildOff));
            for (uint16_t i = 0; i < key_count; ++i) {
                const std::byte* slot = page_bytes.data() + kSlottedIntDirOff + i * 4;
                const uint16_t off = raw_u16(slot);
                const uint16_t len = raw_u16(slot + 2);
                if (len < 10 || static_cast<std::size_t>(off) + len > PAGE_SIZE) {
                    return make_error(ErrorCode::CorruptPage,
                                      "Slotted B+ Tree internal entry out of bounds");
                }
                BinaryReader r(std::span<const std::byte>(page_bytes.data() + off, len));
                auto k = r.read_value();
                auto rid = r.read_rid();
                auto child = r.read_u32();
                if (!k || !rid || !child) {
                    return make_error(ErrorCode::CorruptPage,
                                      "Corrupt slotted B+ Tree internal entry");
                }
                node.internal_keys.push_back(CompositeKey{std::move(*k), *rid});
                node.children.push_back(*child);
            }
        }
        return node;
    }

    // Legacy v1/v2 format fallback
    BinaryReader r(page_bytes.subspan(kBTreeHdrSize));
    if (node.is_leaf) {
        node.leaf_entries.reserve(key_count);
        for (uint16_t i = 0; i < key_count; ++i) {
            auto k = r.read_value();
            auto rid = r.read_rid();
            if (!k || !rid) {
                return make_error(ErrorCode::CorruptPage, "Corrupt B+ Tree leaf entry");
            }
            node.leaf_entries.push_back(IndexEntry{std::move(*k), *rid});
        }
    } else {
        node.internal_keys.reserve(key_count);
        for (uint16_t i = 0; i < key_count; ++i) {
            auto k = r.read_value();
            auto rid = r.read_rid();
            if (!k || !rid) {
                return make_error(ErrorCode::CorruptPage, "Corrupt B+ Tree internal key");
            }
            node.internal_keys.push_back(CompositeKey{std::move(*k), *rid});
        }
        node.children.reserve(static_cast<std::size_t>(key_count) + 1);
        for (std::size_t i = 0; i <= key_count; ++i) {
            auto child = r.read_u32();
            if (!child) {
                return make_error(ErrorCode::CorruptPage, "Corrupt B+ Tree child PageID");
            }
            node.children.push_back(*child);
        }
    }

    return node;
}

Result<BPlusTree::Node> BPlusTree::read_node(PageID page_id) const
{
    auto guard = buffer_pool_->fetch_page_read(page_id);
    if (!guard) {
        return std::unexpected(guard.error());
    }
    return parse_node(page_id, guard->data());
}

Result<void> BPlusTree::write_node_to_guard(const Node& node, storage::WritePageGuard& guard,
                                            transaction::Transaction* txn)
{
    std::array<std::byte, PAGE_SIZE> before_image{};
    if (txn != nullptr && txn_manager_ != nullptr) {
        std::memcpy(before_image.data(), guard.const_data().data(), PAGE_SIZE);
    }

    const LSN existing_lsn = storage::read_page_lsn(guard.const_data());
    std::byte* out = guard.data().data();
    std::memset(out, 0, PAGE_SIZE);

    const uint16_t key_count = static_cast<uint16_t>(
        node.is_leaf ? node.leaf_entries.size() : node.internal_keys.size());

    bool use_packed = is_fixed_key_type(node.key_type);
    if (use_packed) {
        if (node.is_leaf) {
            for (const auto& e : node.leaf_entries) {
                if (value_type(e.key) != node.key_type) {
                    use_packed = false;
                    break;
                }
            }
        } else {
            for (const auto& ck : node.internal_keys) {
                if (value_type(ck.key) != node.key_type) {
                    use_packed = false;
                    break;
                }
            }
        }
    }

    const uint16_t mode_flag = use_packed ? kFlagPackedFixed : kFlagSlotted;
    const uint16_t flags_leaf = static_cast<uint16_t>(mode_flag | (node.is_leaf ? 1U : 0U));

    put_u64(out + kHdrLsn, existing_lsn);
    put_u32(out + kHdrPageId, node.page_id);
    put_u32(out + kHdrParentId, node.parent_page_id);
    put_u32(out + kHdrNextId, node.next_page_id);
    put_u32(out + kHdrPrevId, node.prev_page_id);
    put_u16(out + kHdrFlagsLeaf, flags_leaf);
    put_u16(out + kHdrKeyCount, key_count);
    out[kHdrKeyType] = static_cast<std::byte>(static_cast<uint8_t>(node.key_type));
    out[kHdrIsUnique] = static_cast<std::byte>(node.is_unique ? 1U : 0U);
    put_u16(out + kHdrChecksum, 0U);

    if (use_packed) {
        if (node.is_leaf) {
            const std::size_t need = kBTreeHdrSize + static_cast<std::size_t>(key_count) * kPackedLeafEntry;
            if (need > PAGE_SIZE) {
                return make_error(ErrorCode::OutOfMemory, "Packed B+ Tree leaf overflows page");
            }
            for (uint16_t i = 0; i < key_count; ++i) {
                uint64_t raw_k = 0;
                (void)encode_fixed_key8(node.leaf_entries[i].key, node.key_type, raw_k);
                std::byte* ep = out + kBTreeHdrSize + i * kPackedLeafEntry;
                put_u64(ep, raw_k);
                put_rid(ep + 8, node.leaf_entries[i].rid);
            }
        } else {
            const std::size_t need =
                kPackedIntEntriesOff + static_cast<std::size_t>(key_count) * kPackedInternalEntry;
            if (need > PAGE_SIZE ||
                (key_count > 0 && node.children.size() != static_cast<std::size_t>(key_count) + 1U)) {
                return make_error(ErrorCode::OutOfMemory, "Packed B+ Tree internal node overflows page");
            }
            put_u32(out + kPackedIntLeftChildOff,
                    node.children.empty() ? INVALID_PAGE_ID : node.children[0]);
            for (uint16_t i = 0; i < key_count; ++i) {
                uint64_t raw_k = 0;
                (void)encode_fixed_key8(node.internal_keys[i].key, node.key_type, raw_k);
                std::byte* ep = out + kPackedIntEntriesOff + i * kPackedInternalEntry;
                put_u64(ep, raw_k);
                put_rid(ep + 8, node.internal_keys[i].rid);
                put_u32(ep + 14, node.children[i + 1U]);
            }
        }
    } else {
        uint16_t write_end = static_cast<uint16_t>(PAGE_SIZE);
        if (node.is_leaf) {
            const std::size_t dir_end = kSlottedLeafDirOff + static_cast<std::size_t>(key_count) * 4;
            for (uint16_t i = 0; i < key_count; ++i) {
                const std::size_t plen = serialized_value_size(node.leaf_entries[i].key) + 6;
                if (write_end < dir_end + plen) {
                    return make_error(ErrorCode::OutOfMemory, "Slotted B+ Tree leaf overflows page");
                }
                write_end = static_cast<uint16_t>(write_end - plen);
                BinaryWriter pw(std::span<std::byte>(out + write_end, plen));
                if (auto r = pw.write_value(node.leaf_entries[i].key); !r) return r;
                if (auto r = pw.write_rid(node.leaf_entries[i].rid); !r) return r;
                std::byte* slot = out + kSlottedLeafDirOff + i * 4;
                put_u16(slot, write_end);
                put_u16(slot + 2, static_cast<uint16_t>(plen));
            }
        } else {
            if (key_count > 0 &&
                node.children.size() != static_cast<std::size_t>(key_count) + 1U) {
                return make_error(ErrorCode::CorruptPage, "Internal node child count mismatch");
            }
            put_u32(out + kSlottedIntLeftChildOff,
                    node.children.empty() ? INVALID_PAGE_ID : node.children[0]);
            const std::size_t dir_end = kSlottedIntDirOff + static_cast<std::size_t>(key_count) * 4;
            for (uint16_t i = 0; i < key_count; ++i) {
                const std::size_t plen = serialized_value_size(node.internal_keys[i].key) + 10;
                if (write_end < dir_end + plen) {
                    return make_error(ErrorCode::OutOfMemory,
                                      "Slotted B+ Tree internal node overflows page");
                }
                write_end = static_cast<uint16_t>(write_end - plen);
                BinaryWriter pw(std::span<std::byte>(out + write_end, plen));
                if (auto r = pw.write_value(node.internal_keys[i].key); !r) return r;
                if (auto r = pw.write_rid(node.internal_keys[i].rid); !r) return r;
                if (auto r = pw.write_u32(node.children[i + 1U]); !r) return r;
                std::byte* slot = out + kSlottedIntDirOff + i * 4;
                put_u16(slot, write_end);
                put_u16(slot + 2, static_cast<uint16_t>(plen));
            }
        }
        put_u16(out + kSlottedFreeEndOff, write_end);
        put_u16(out + kSlottedFragOff, 0U);
    }

    if (txn != nullptr && txn_manager_ != nullptr) {
        auto lsn = txn_manager_->log_page_write(*txn, node.page_id, before_image,
                                                guard.const_data());
        if (!lsn) {
            return std::unexpected(lsn.error());
        }
        storage::write_page_lsn(guard.data(), *lsn);
    }
    return {};
}

Result<void> BPlusTree::write_leaf_physiological(const Node& node, storage::WritePageGuard& guard,
                                                 transaction::Transaction* txn, bool is_insert,
                                                 const Value& key, RID rid)
{
    if (auto r = write_node_to_guard(node, guard, /*txn=*/nullptr); !r) {
        return r;
    }
    return log_physiological_entry(txn_manager_, txn, node.page_id, guard, is_insert, key, rid);
}

Result<void> BPlusTree::write_node(
    const Node& node, transaction::Transaction* txn,
    std::unordered_map<PageID, storage::WritePageGuard>* held_latches)
{
    if (held_latches != nullptr) {
        if (auto it = held_latches->find(node.page_id); it != held_latches->end()) {
            return write_node_to_guard(node, it->second, txn);
        }
    }
    auto guard = buffer_pool_->fetch_page_write(node.page_id);
    if (!guard) {
        return std::unexpected(guard.error());
    }
    return write_node_to_guard(node, *guard, txn);
}

Result<BPlusTree::Node> BPlusTree::allocate_node(bool is_leaf, transaction::Transaction* txn)
{
    PageID pid = INVALID_PAGE_ID;
    {
        auto guard = buffer_pool_->new_page(pid);
        if (!guard) {
            return std::unexpected(guard.error());
        }
    }

    Node node{};
    node.page_id = pid;
    node.parent_page_id = INVALID_PAGE_ID;
    node.next_page_id = INVALID_PAGE_ID;
    node.prev_page_id = INVALID_PAGE_ID;
    node.is_leaf = is_leaf;
    node.key_type = key_type_;
    node.is_unique = unique_;

    if (auto res = write_node(node, txn); !res) {
        return std::unexpected(res.error());
    }
    return node;
}

Result<void> BPlusTree::set_root(PageID new_root)
{
    root_page_id_ = new_root;
    if (on_root_change_) {
        return on_root_change_(new_root);
    }
    return {};
}

Result<void> BPlusTree::update_parent_pointer(
    PageID child_id, PageID new_parent_id, transaction::Transaction* txn,
    std::unordered_map<PageID, storage::WritePageGuard>* held_latches)
{
    if (held_latches != nullptr) {
        if (auto it = held_latches->find(child_id); it != held_latches->end()) {
            auto child = parse_node(child_id, it->second.const_data());
            if (!child) {
                return std::unexpected(child.error());
            }
            child->parent_page_id = new_parent_id;
            return write_node_to_guard(*child, it->second, txn);
        }
    }
    auto guard = buffer_pool_->fetch_page_write(child_id);
    if (!guard) {
        return std::unexpected(guard.error());
    }
    auto child = parse_node(child_id, guard->const_data());
    if (!child) {
        return std::unexpected(child.error());
    }
    child->parent_page_id = new_parent_id;
    return write_node_to_guard(*child, *guard, txn);
}

// ---- Tree Traversal (with Read Latch Crabbing) ----

Result<storage::ReadPageGuard> BPlusTree::find_leaf_crabbed_read_raw(
    const CompositeKey& target) const
{
    std::array<PageID, kMaxTreeDepth> visited{};
    std::size_t depth = 0;
    std::shared_lock<std::shared_mutex> tree_lk(*tree_latch_);
    PageID cur_id = root_page_id_;
    if (cur_id == INVALID_PAGE_ID) {
        return make_error(ErrorCode::CorruptPage, "B+ Tree has INVALID_PAGE_ID root");
    }

    auto cur_guard = buffer_pool_->fetch_page_read(cur_id);
    if (!cur_guard) {
        return std::unexpected(cur_guard.error());
    }
    visited[depth++] = cur_id;

    while (true) {
        const auto page = cur_guard->data();
        uint16_t mode = 0;
        uint16_t kc = 0;
        DataType ktype = DataType::INT64;
        bool is_leaf = false;
        if (auto v = validate_raw_header(cur_id, page, mode, kc, ktype, is_leaf); !v) {
            return std::unexpected(v.error());
        }
        if (is_leaf) {
            return std::move(*cur_guard);
        }

        PageID child_id = INVALID_PAGE_ID;
        if (mode == kFlagPackedFixed || mode == kFlagSlotted) {
            auto cid = raw_internal_find_child(page, mode, ktype, kc, target.key, target.rid);
            if (!cid) return std::unexpected(cid.error());
            child_id = *cid;
        } else {
            auto node = parse_node(cur_id, page);
            if (!node) return std::unexpected(node.error());
            auto it = std::upper_bound(
                node->internal_keys.begin(), node->internal_keys.end(), target,
                [](const CompositeKey& t, const CompositeKey& sep) {
                    return compare_composite(t, sep) < 0;
                });
            const std::size_t child_idx =
                static_cast<std::size_t>(std::distance(node->internal_keys.begin(), it));
            if (child_idx >= node->children.size()) {
                return make_error(ErrorCode::CorruptPage,
                                  "Internal B+ Tree node child index out of bounds");
            }
            child_id = node->children[child_idx];
        }

        if (depth >= kMaxTreeDepth) {
            return make_error(ErrorCode::CorruptPage,
                              "Cycle or excessive depth in B+ Tree traversal");
        }
        for (std::size_t i = 0; i < depth; ++i) {
            if (visited[i] == child_id) {
                return make_error(ErrorCode::CorruptPage,
                                  "Cycle or excessive depth in B+ Tree traversal");
            }
        }
        visited[depth++] = child_id;

        auto child_guard = buffer_pool_->fetch_page_read(child_id);
        if (!child_guard) {
            return std::unexpected(child_guard.error());
        }
        cur_guard = std::move(child_guard);
        cur_id = child_id;
    }
}

Result<storage::ReadPageGuard> BPlusTree::find_leftmost_leaf_crabbed_raw() const
{
    std::array<PageID, kMaxTreeDepth> visited{};
    std::size_t depth = 0;
    std::shared_lock<std::shared_mutex> tree_lk(*tree_latch_);
    PageID cur_id = root_page_id_;
    if (cur_id == INVALID_PAGE_ID) {
        return make_error(ErrorCode::CorruptPage, "B+ Tree has INVALID_PAGE_ID root");
    }

    auto cur_guard = buffer_pool_->fetch_page_read(cur_id);
    if (!cur_guard) {
        return std::unexpected(cur_guard.error());
    }
    visited[depth++] = cur_id;

    while (true) {
        const auto page = cur_guard->data();
        uint16_t mode = 0;
        uint16_t kc = 0;
        DataType ktype = DataType::INT64;
        bool is_leaf = false;
        if (auto v = validate_raw_header(cur_id, page, mode, kc, ktype, is_leaf); !v) {
            return std::unexpected(v.error());
        }
        if (is_leaf) {
            return std::move(*cur_guard);
        }

        PageID child_id = INVALID_PAGE_ID;
        if (mode == kFlagPackedFixed || mode == kFlagSlotted) {
            auto cid = raw_internal_edge_child(page, mode, kc, /*rightmost=*/false);
            if (!cid) return std::unexpected(cid.error());
            child_id = *cid;
        } else {
            auto node = parse_node(cur_id, page);
            if (!node) return std::unexpected(node.error());
            if (node->children.empty()) {
                return make_error(ErrorCode::CorruptPage, "Internal B+ Tree node has no children");
            }
            child_id = node->children.front();
        }

        if (depth >= kMaxTreeDepth) {
            return make_error(ErrorCode::CorruptPage,
                              "Cycle or excessive depth in B+ Tree traversal");
        }
        for (std::size_t i = 0; i < depth; ++i) {
            if (visited[i] == child_id) {
                return make_error(ErrorCode::CorruptPage,
                                  "Cycle or excessive depth in B+ Tree traversal");
            }
        }
        visited[depth++] = child_id;

        auto child_guard = buffer_pool_->fetch_page_read(child_id);
        if (!child_guard) {
            return std::unexpected(child_guard.error());
        }
        cur_guard = std::move(child_guard);
        cur_id = child_id;
        if (tree_lk.owns_lock()) {
            tree_lk.unlock();
        }
    }
}

Result<storage::ReadPageGuard> BPlusTree::find_rightmost_leaf_crabbed_raw() const
{
    std::array<PageID, kMaxTreeDepth> visited{};
    std::size_t depth = 0;
    std::shared_lock<std::shared_mutex> tree_lk(*tree_latch_);
    PageID cur_id = root_page_id_;
    if (cur_id == INVALID_PAGE_ID) {
        return make_error(ErrorCode::CorruptPage, "B+ Tree has INVALID_PAGE_ID root");
    }

    auto cur_guard = buffer_pool_->fetch_page_read(cur_id);
    if (!cur_guard) {
        return std::unexpected(cur_guard.error());
    }
    visited[depth++] = cur_id;

    while (true) {
        const auto page = cur_guard->data();
        uint16_t mode = 0;
        uint16_t kc = 0;
        DataType ktype = DataType::INT64;
        bool is_leaf = false;
        if (auto v = validate_raw_header(cur_id, page, mode, kc, ktype, is_leaf); !v) {
            return std::unexpected(v.error());
        }
        if (is_leaf) {
            return std::move(*cur_guard);
        }

        PageID child_id = INVALID_PAGE_ID;
        if (mode == kFlagPackedFixed || mode == kFlagSlotted) {
            auto cid = raw_internal_edge_child(page, mode, kc, /*rightmost=*/true);
            if (!cid) return std::unexpected(cid.error());
            child_id = *cid;
        } else {
            auto node = parse_node(cur_id, page);
            if (!node) return std::unexpected(node.error());
            if (node->children.empty()) {
                return make_error(ErrorCode::CorruptPage, "Internal B+ Tree node has no children");
            }
            child_id = node->children.back();
        }

        if (depth >= kMaxTreeDepth) {
            return make_error(ErrorCode::CorruptPage,
                              "Cycle or excessive depth in B+ Tree traversal");
        }
        for (std::size_t i = 0; i < depth; ++i) {
            if (visited[i] == child_id) {
                return make_error(ErrorCode::CorruptPage,
                                  "Cycle or excessive depth in B+ Tree traversal");
            }
        }
        visited[depth++] = child_id;

        auto child_guard = buffer_pool_->fetch_page_read(child_id);
        if (!child_guard) {
            return std::unexpected(child_guard.error());
        }
        cur_guard = std::move(child_guard);
        cur_id = child_id;
        if (tree_lk.owns_lock()) {
            tree_lk.unlock();
        }
    }
}

Result<std::pair<storage::ReadPageGuard, BPlusTree::Node>> BPlusTree::find_leaf_crabbed_read(
    const CompositeKey& target) const
{
    auto g = find_leaf_crabbed_read_raw(target);
    if (!g) return std::unexpected(g.error());
    auto node = parse_node(g->page_id(), g->data());
    if (!node) return std::unexpected(node.error());
    return std::make_pair(std::move(*g), std::move(*node));
}

Result<std::pair<storage::ReadPageGuard, BPlusTree::Node>>
BPlusTree::find_leftmost_leaf_crabbed() const
{
    auto g = find_leftmost_leaf_crabbed_raw();
    if (!g) return std::unexpected(g.error());
    auto node = parse_node(g->page_id(), g->data());
    if (!node) return std::unexpected(node.error());
    return std::make_pair(std::move(*g), std::move(*node));
}

Result<PageID> BPlusTree::find_leaf_page(const CompositeKey& target) const
{
    auto res = find_leaf_crabbed_read_raw(target);
    if (!res) {
        return std::unexpected(res.error());
    }
    return res->page_id();
}

Result<PageID> BPlusTree::find_leftmost_leaf() const
{
    auto res = find_leftmost_leaf_crabbed_raw();
    if (!res) {
        return std::unexpected(res.error());
    }
    return res->page_id();
}

Result<std::pair<storage::ReadPageGuard, BPlusTree::Node>>
BPlusTree::find_rightmost_leaf_crabbed() const
{
    auto g = find_rightmost_leaf_crabbed_raw();
    if (!g) return std::unexpected(g.error());
    auto node = parse_node(g->page_id(), g->data());
    if (!node) return std::unexpected(node.error());
    return std::make_pair(std::move(*g), std::move(*node));
}

Result<PageID> BPlusTree::find_rightmost_leaf() const
{
    auto res = find_rightmost_leaf_crabbed_raw();
    if (!res) {
        return std::unexpected(res.error());
    }
    return res->page_id();
}

// ---- Lookup ----

Result<std::optional<RID>> BPlusTree::find(const Value& key) const
{
    const CompositeKey probe{key, RID{0, 0}};
    auto cur_guard = find_leaf_crabbed_read_raw(probe);
    if (!cur_guard) {
        return std::unexpected(cur_guard.error());
    }

    std::array<PageID, 64> small_visited{};
    std::size_t visited_count = 0;
    std::unordered_set<PageID> overflow_visited;
    PageID cur_id = cur_guard->page_id();
    small_visited[visited_count++] = cur_id;

    while (true) {
        const auto page = cur_guard->data();
        uint16_t mode = 0;
        uint16_t kc = 0;
        DataType ktype = DataType::INT64;
        bool is_leaf = false;
        if (auto v = validate_raw_header(cur_id, page, mode, kc, ktype, is_leaf); !v) {
            return std::unexpected(v.error());
        }
        if (!is_leaf) {
            return make_error(ErrorCode::CorruptPage,
                              "Non-leaf page encountered in B+ Tree leaf chain");
        }

        if (mode == kFlagPackedFixed || mode == kFlagSlotted) {
            const uint16_t idx = raw_leaf_lower_bound_key(page, mode, ktype, kc, key);
            if (idx < kc) {
                if (raw_leaf_compare_key_at(page, mode, ktype, idx, key) == 0) {
                    return raw_leaf_rid_at(page, mode, idx);
                }
                return std::nullopt;
            }
        } else {
            auto node = parse_node(cur_id, page);
            if (!node) return std::unexpected(node.error());
            auto it = std::lower_bound(
                node->leaf_entries.begin(), node->leaf_entries.end(), key,
                [](const IndexEntry& entry, const Value& k) {
                    return compare_keys(entry.key, k) < 0;
                });
            if (it != node->leaf_entries.end()) {
                if (compare_keys(it->key, key) == 0) {
                    return it->rid;
                }
                return std::nullopt;
            }
        }

        const PageID next_id = raw_u32(page.data() + kHdrNextId);
        if (next_id == INVALID_PAGE_ID) {
            break;
        }
        if (visited_count < small_visited.size()) {
            for (std::size_t i = 0; i < visited_count; ++i) {
                if (small_visited[i] == next_id) {
                    return make_error(ErrorCode::CorruptPage,
                                      "Cycle detected in B+ Tree leaf chain");
                }
            }
            small_visited[visited_count++] = next_id;
        } else {
            if (overflow_visited.empty()) {
                overflow_visited.insert(small_visited.begin(), small_visited.end());
            }
            if (!overflow_visited.insert(next_id).second) {
                return make_error(ErrorCode::CorruptPage,
                                  "Cycle detected in B+ Tree leaf chain");
            }
        }

        auto next_guard = buffer_pool_->fetch_page_read(next_id);
        if (!next_guard) {
            return std::unexpected(next_guard.error());
        }
        cur_guard = std::move(*next_guard);
        cur_id = next_id;
    }
    return std::nullopt;
}

Result<std::vector<RID>> BPlusTree::find_all(const Value& key) const
{
    std::vector<RID> results;
    auto iter = range_scan(key, key, true, true);
    while (true) {
        auto item = iter.next();
        if (!item) {
            return std::unexpected(item.error());
        }
        if (!item->has_value()) {
            break;
        }
        results.push_back((*item)->rid);
    }
    return results;
}

// ---- Insert & Split ----

Result<void> BPlusTree::insert(const Value& key, RID rid, transaction::Transaction* txn)
{
    const CompositeKey target{key, rid};
    const std::size_t entry_bytes = serialized_value_size(key) + 6;

    // Optimistic pass: read-crab to leaf, upgrade only the leaf to a write latch and mutate in-place.
    {
        auto leaf_raw = find_leaf_crabbed_read_raw(target);
        if (!leaf_raw) {
            return std::unexpected(leaf_raw.error());
        }
        const PageID leaf_id = leaf_raw->page_id();
        leaf_raw->drop();

        std::shared_lock<std::shared_mutex> tree_lk(*tree_latch_);
        auto leaf_guard = buffer_pool_->fetch_page_write(leaf_id);
        if (!leaf_guard) {
            return std::unexpected(leaf_guard.error());
        }
        auto page = leaf_guard->data();
        uint16_t mode = 0;
        uint16_t kc = 0;
        DataType ktype = DataType::INT64;
        bool is_leaf = false;
        if (auto v = validate_raw_header(leaf_id, page, mode, kc, ktype, is_leaf); !v) {
            return std::unexpected(v.error());
        }

        const bool max_order_ok = (max_order_ == 0 || static_cast<std::size_t>(kc) < max_order_);
        if (is_leaf && max_order_ok && (mode == kFlagPackedFixed || mode == kFlagSlotted)) {
            const PageID prev_id = raw_u32(page.data() + kHdrPrevId);
            const PageID next_id = raw_u32(page.data() + kHdrNextId);
            const bool lower_ok =
                prev_id == INVALID_PAGE_ID ||
                (kc > 0 && raw_leaf_compare_composite_at(page, mode, ktype, 0, key, rid) <= 0);
            const bool upper_ok =
                next_id == INVALID_PAGE_ID ||
                (kc > 0 &&
                 raw_leaf_compare_composite_at(page, mode, ktype, static_cast<uint16_t>(kc - 1U),
                                               key, rid) >= 0);

            uint64_t packed_key = 0;
            const bool can_stay_packed =
                (mode == kFlagPackedFixed) && encode_fixed_key8(key, ktype, packed_key);
            const bool has_space =
                can_stay_packed
                    ? (kBTreeHdrSize + (static_cast<std::size_t>(kc) + 1U) * kPackedLeafEntry <=
                       PAGE_SIZE)
                    : (mode == kFlagSlotted && slotted_leaf_has_space(page, kc, entry_bytes));

            if (lower_ok && upper_ok && has_space) {
                if (unique_) {
                    const uint16_t ki = raw_leaf_lower_bound_key(page, mode, ktype, kc, key);
                    if (ki < kc && raw_leaf_compare_key_at(page, mode, ktype, ki, key) == 0) {
                        return make_error(ErrorCode::DuplicateKey,
                                          "Duplicate key violation in unique index: " +
                                              value_to_string(key));
                    }
                    if (ki == kc && next_id != INVALID_PAGE_ID) {
                        auto next_guard = buffer_pool_->fetch_page_read(next_id);
                        if (!next_guard) {
                            return std::unexpected(next_guard.error());
                        }
                        uint16_t nm = 0;
                        uint16_t nkc = 0;
                        DataType nkt = DataType::INT64;
                        bool nil = false;
                        if (auto nv = validate_raw_header(next_id, next_guard->data(), nm, nkc,
                                                          nkt, nil);
                            !nv) {
                            return std::unexpected(nv.error());
                        }
                        if (nil && nkc > 0) {
                            const bool dup =
                                (nm == kFlagPackedFixed || nm == kFlagSlotted)
                                    ? (raw_leaf_compare_key_at(next_guard->data(), nm, nkt, 0,
                                                               key) == 0)
                                    : [&]() {
                                          auto nn = parse_node(next_id, next_guard->data());
                                          return nn && !nn->leaf_entries.empty() &&
                                                 compare_keys(nn->leaf_entries.front().key, key) ==
                                                     0;
                                      }();
                            if (dup) {
                                return make_error(ErrorCode::DuplicateKey,
                                                  "Duplicate key violation in unique index: " +
                                                      value_to_string(key));
                            }
                        }
                    }
                }

                const uint16_t pos =
                    raw_leaf_lower_bound_composite(page, mode, ktype, kc, key, rid);
                if (pos < kc &&
                    raw_leaf_compare_composite_at(page, mode, ktype, pos, key, rid) == 0) {
                    return make_error(ErrorCode::DuplicateKey,
                                      "Duplicate (key, RID) entry in B+ Tree");
                }

                if (can_stay_packed) {
                    std::byte* base = page.data() + kBTreeHdrSize;
                    std::byte* dst = base + static_cast<std::size_t>(pos) * kPackedLeafEntry;
                    if (pos < kc) {
                        std::memmove(dst + kPackedLeafEntry, dst,
                                     static_cast<std::size_t>(kc - pos) * kPackedLeafEntry);
                    }
                    put_u64(dst, packed_key);
                    put_rid(dst + 8, rid);
                    put_u16(page.data() + kHdrKeyCount, static_cast<uint16_t>(kc + 1U));
                    return log_physiological_entry(txn_manager_, txn, leaf_id, *leaf_guard,
                                                   /*is_insert=*/true, key, rid);
                }

                if (mode == kFlagSlotted) {
                    std::array<std::byte, 256> stack_p{};
                    std::vector<std::byte> heap_p;
                    std::span<std::byte> payload;
                    if (entry_bytes <= stack_p.size()) {
                        payload = std::span<std::byte>(stack_p.data(), entry_bytes);
                    } else {
                        heap_p.resize(entry_bytes);
                        payload = heap_p;
                    }
                    BinaryWriter pw(payload);
                    if (auto r = pw.write_value(key); !r) return r;
                    if (auto r = pw.write_rid(rid); !r) return r;
                    if (auto r = slotted_leaf_insert_at(page, kc, pos, payload); !r) return r;
                    return log_physiological_entry(txn_manager_, txn, leaf_id, *leaf_guard,
                                                   /*is_insert=*/true, key, rid);
                }
            }
        }
    }

    // Pessimistic write-crabbing pass: hold exclusive latches on unsafe ancestors.
    std::unique_lock<std::shared_mutex> tree_lk(*tree_latch_);

    std::unordered_map<PageID, storage::WritePageGuard> held_latches;
    PageID cur_id = root_page_id_;
    auto cur_guard = buffer_pool_->fetch_page_write(cur_id);
    if (!cur_guard) {
        return std::unexpected(cur_guard.error());
    }
    auto cur_node = parse_node(cur_id, cur_guard->const_data());
    if (!cur_node) {
        return std::unexpected(cur_node.error());
    }

    while (!cur_node->is_leaf) {
        auto it = std::upper_bound(
            cur_node->internal_keys.begin(), cur_node->internal_keys.end(), target,
            [](const CompositeKey& t, const CompositeKey& sep) {
                return compare_composite(t, sep) < 0;
            });
        const std::size_t child_idx =
            static_cast<std::size_t>(std::distance(cur_node->internal_keys.begin(), it));
        if (child_idx >= cur_node->children.size()) {
            return make_error(ErrorCode::CorruptPage,
                              "Internal B+ Tree node child index out of bounds");
        }
        const PageID child_id = cur_node->children[child_idx];
        auto child_guard = buffer_pool_->fetch_page_write(child_id);
        if (!child_guard) {
            return std::unexpected(child_guard.error());
        }
        auto child_node = parse_node(child_id, child_guard->const_data());
        if (!child_node) {
            return std::unexpected(child_node.error());
        }

        held_latches.emplace(cur_id, std::move(*cur_guard));
        if (is_safe_for_insert(*child_node, entry_bytes)) {
            held_latches.clear();
        }
        cur_id = child_id;
        cur_guard = std::move(*child_guard);
        cur_node = std::move(*child_node);
    }

    held_latches.emplace(cur_id, std::move(*cur_guard));
    Node& leaf = *cur_node;

    if (unique_) {
        auto key_it = std::lower_bound(
            leaf.leaf_entries.begin(), leaf.leaf_entries.end(), key,
            [](const IndexEntry& e, const Value& k) {
                return compare_keys(e.key, k) < 0;
            });
        if (key_it != leaf.leaf_entries.end() && compare_keys(key_it->key, key) == 0) {
            return make_error(ErrorCode::DuplicateKey,
                              "Duplicate key violation in unique index: " + value_to_string(key));
        }
        if (key_it == leaf.leaf_entries.end() && leaf.next_page_id != INVALID_PAGE_ID) {
            auto next_node = read_node(leaf.next_page_id);
            if (!next_node) {
                return std::unexpected(next_node.error());
            }
            if (next_node->is_leaf && !next_node->leaf_entries.empty() &&
                compare_keys(next_node->leaf_entries.front().key, key) == 0) {
                return make_error(ErrorCode::DuplicateKey,
                                  "Duplicate key violation in unique index: " + value_to_string(key));
            }
        }
    }

    auto pos = std::lower_bound(
        leaf.leaf_entries.begin(), leaf.leaf_entries.end(), target,
        [](const IndexEntry& e, const CompositeKey& t) {
            return compare_composite(CompositeKey{e.key, e.rid}, t) < 0;
        });

    if (pos != leaf.leaf_entries.end() &&
        compare_composite(CompositeKey{pos->key, pos->rid}, target) == 0) {
        return make_error(ErrorCode::DuplicateKey, "Duplicate (key, RID) entry in B+ Tree");
    }

    leaf.leaf_entries.insert(pos, IndexEntry{key, rid});

    if (!node_overflows(leaf)) {
        if (auto it = held_latches.find(leaf.page_id); it != held_latches.end()) {
            return write_leaf_physiological(leaf, it->second, txn, /*is_insert=*/true, key, rid);
        }
        return write_node(leaf, txn, &held_latches);
    }

    // Split leaf node into left (leaf) and right (new_leaf).
    auto right_res = allocate_node(true, txn);
    if (!right_res) {
        return std::unexpected(right_res.error());
    }
    Node right = std::move(*right_res);

    const std::size_t mid = leaf.leaf_entries.size() / 2;
    right.leaf_entries.assign(leaf.leaf_entries.begin() + static_cast<std::ptrdiff_t>(mid),
                              leaf.leaf_entries.end());
    leaf.leaf_entries.erase(leaf.leaf_entries.begin() + static_cast<std::ptrdiff_t>(mid),
                            leaf.leaf_entries.end());

    // Maintain doubly-linked leaf chain.
    right.next_page_id = leaf.next_page_id;
    right.prev_page_id = leaf.page_id;
    right.parent_page_id = leaf.parent_page_id;
    leaf.next_page_id = right.page_id;

    if (right.next_page_id != INVALID_PAGE_ID) {
        auto old_next = read_node(right.next_page_id);
        if (!old_next) {
            return std::unexpected(old_next.error());
        }
        old_next->prev_page_id = right.page_id;
        if (auto res = write_node(*old_next, txn, &held_latches); !res) {
            return res;
        }
    }

    if (auto res = write_node(leaf, txn, &held_latches); !res) {
        return res;
    }
    if (auto res = write_node(right, txn, &held_latches); !res) {
        return res;
    }

    const CompositeKey sep_key{right.leaf_entries.front().key, right.leaf_entries.front().rid};
    return insert_into_parent(leaf.page_id, sep_key, right.page_id, txn, &held_latches);
}

Result<void> BPlusTree::insert_into_parent(
    PageID left_id, const CompositeKey& sep_key, PageID right_id, transaction::Transaction* txn,
    std::unordered_map<PageID, storage::WritePageGuard>* held_latches)
{
    Node left_node{};
    if (held_latches != nullptr) {
        if (auto it = held_latches->find(left_id); it != held_latches->end()) {
            auto parsed = parse_node(left_id, it->second.const_data());
            if (!parsed) return std::unexpected(parsed.error());
            left_node = std::move(*parsed);
        } else {
            auto r = read_node(left_id);
            if (!r) return std::unexpected(r.error());
            left_node = std::move(*r);
        }
    } else {
        auto r = read_node(left_id);
        if (!r) return std::unexpected(r.error());
        left_node = std::move(*r);
    }
    const PageID parent_id = left_node.parent_page_id;

    if (parent_id == INVALID_PAGE_ID) {
        // Create new root internal node.
        auto new_root_res = allocate_node(false, txn);
        if (!new_root_res) {
            return std::unexpected(new_root_res.error());
        }
        Node new_root = std::move(*new_root_res);
        new_root.internal_keys.push_back(sep_key);
        new_root.children.push_back(left_id);
        new_root.children.push_back(right_id);

        if (auto res = write_node(new_root, txn, held_latches); !res) {
            return res;
        }
        if (auto res = update_parent_pointer(left_id, new_root.page_id, txn, held_latches); !res) {
            return res;
        }
        if (auto res = update_parent_pointer(right_id, new_root.page_id, txn, held_latches); !res) {
            return res;
        }
        return set_root(new_root.page_id);
    }

    Node parent{};
    if (held_latches != nullptr) {
        if (auto it = held_latches->find(parent_id); it != held_latches->end()) {
            auto parsed = parse_node(parent_id, it->second.const_data());
            if (!parsed) return std::unexpected(parsed.error());
            parent = std::move(*parsed);
        } else {
            auto r = read_node(parent_id);
            if (!r) return std::unexpected(r.error());
            parent = std::move(*r);
        }
    } else {
        auto r = read_node(parent_id);
        if (!r) return std::unexpected(r.error());
        parent = std::move(*r);
    }

    auto child_it = std::find(parent.children.begin(), parent.children.end(), left_id);
    if (child_it == parent.children.end()) {
        return make_error(ErrorCode::CorruptPage, "Left child missing from parent B+ Tree node");
    }
    const std::size_t idx =
        static_cast<std::size_t>(std::distance(parent.children.begin(), child_it));

    parent.internal_keys.insert(parent.internal_keys.begin() + static_cast<std::ptrdiff_t>(idx),
                                sep_key);
    parent.children.insert(parent.children.begin() + static_cast<std::ptrdiff_t>(idx + 1),
                           right_id);

    if (!node_overflows(parent)) {
        return write_node(parent, txn, held_latches);
    }

    return split_internal(parent, txn, held_latches);
}

Result<void> BPlusTree::split_internal(
    Node& node, transaction::Transaction* txn,
    std::unordered_map<PageID, storage::WritePageGuard>* held_latches)
{
    auto right_res = allocate_node(false, txn);
    if (!right_res) {
        return std::unexpected(right_res.error());
    }
    Node right = std::move(*right_res);
    right.parent_page_id = node.parent_page_id;

    const std::size_t mid = node.internal_keys.size() / 2;
    const CompositeKey promoted = node.internal_keys[mid];

    right.internal_keys.assign(
        node.internal_keys.begin() + static_cast<std::ptrdiff_t>(mid + 1),
        node.internal_keys.end());
    right.children.assign(node.children.begin() + static_cast<std::ptrdiff_t>(mid + 1),
                          node.children.end());

    node.internal_keys.erase(node.internal_keys.begin() + static_cast<std::ptrdiff_t>(mid),
                             node.internal_keys.end());
    node.children.erase(node.children.begin() + static_cast<std::ptrdiff_t>(mid + 1),
                        node.children.end());

    if (auto res = write_node(node, txn, held_latches); !res) {
        return res;
    }
    if (auto res = write_node(right, txn, held_latches); !res) {
        return res;
    }

    for (PageID child_id : right.children) {
        if (auto res = update_parent_pointer(child_id, right.page_id, txn, held_latches); !res) {
            return res;
        }
    }

    return insert_into_parent(node.page_id, promoted, right.page_id, txn, held_latches);
}

// ---- Remove, Redistribute & Merge ----

Result<bool> BPlusTree::remove(const Value& key, transaction::Transaction* txn)
{
    auto found = find(key);
    if (!found) {
        return std::unexpected(found.error());
    }
    if (!found->has_value()) {
        return false;
    }
    return remove(key, **found, txn);
}

Result<bool> BPlusTree::remove(const Value& key, RID rid, transaction::Transaction* txn)
{
    const CompositeKey target{key, rid};

    // Optimistic pass: read-crab to leaf, write-latch leaf only if safe, and delete in-place.
    {
        auto leaf_raw = find_leaf_crabbed_read_raw(target);
        if (!leaf_raw) {
            return std::unexpected(leaf_raw.error());
        }
        const PageID leaf_id = leaf_raw->page_id();
        leaf_raw->drop();

        std::shared_lock<std::shared_mutex> tree_lk(*tree_latch_);
        auto leaf_guard = buffer_pool_->fetch_page_write(leaf_id);
        if (!leaf_guard) {
            return std::unexpected(leaf_guard.error());
        }
        auto page = leaf_guard->data();
        uint16_t mode = 0;
        uint16_t kc = 0;
        DataType ktype = DataType::INT64;
        bool is_leaf = false;
        if (auto v = validate_raw_header(leaf_id, page, mode, kc, ktype, is_leaf); !v) {
            return std::unexpected(v.error());
        }

        if (is_leaf && (mode == kFlagPackedFixed || mode == kFlagSlotted)) {
            const PageID prev_id = raw_u32(page.data() + kHdrPrevId);
            const PageID next_id = raw_u32(page.data() + kHdrNextId);
            const bool lower_ok =
                prev_id == INVALID_PAGE_ID ||
                (kc > 0 && raw_leaf_compare_composite_at(page, mode, ktype, 0, key, rid) <= 0);
            if (lower_ok && raw_leaf_is_safe_for_remove(page, mode, kc, max_order_)) {
                const uint16_t pos =
                    raw_leaf_lower_bound_composite(page, mode, ktype, kc, key, rid);
                if (pos < kc &&
                    raw_leaf_compare_composite_at(page, mode, ktype, pos, key, rid) == 0) {
                    if (mode == kFlagPackedFixed) {
                        std::byte* base = page.data() + kBTreeHdrSize;
                        std::byte* dst = base + static_cast<std::size_t>(pos) * kPackedLeafEntry;
                        if (pos + 1U < kc) {
                            std::memmove(dst, dst + kPackedLeafEntry,
                                         static_cast<std::size_t>(kc - pos - 1U) *
                                             kPackedLeafEntry);
                        }
                        put_u16(page.data() + kHdrKeyCount, static_cast<uint16_t>(kc - 1U));
                    } else {
                        slotted_leaf_delete_at(page, kc, pos);
                    }
                    if (auto r = log_physiological_entry(txn_manager_, txn, leaf_id, *leaf_guard,
                                                         /*is_insert=*/false, key, rid);
                        !r) {
                        return std::unexpected(r.error());
                    }
                    return true;
                }
                if (next_id == INVALID_PAGE_ID ||
                    (kc > 0 &&
                     raw_leaf_compare_composite_at(page, mode, ktype,
                                                   static_cast<uint16_t>(kc - 1U), key,
                                                   rid) >= 0)) {
                    return false;
                }
            }
        }
    }

    // Pessimistic write-crabbing pass.
    std::unique_lock<std::shared_mutex> tree_lk(*tree_latch_);
    std::unordered_map<PageID, storage::WritePageGuard> held_latches;
    PageID cur_id = root_page_id_;
    auto cur_guard = buffer_pool_->fetch_page_write(cur_id);
    if (!cur_guard) {
        return std::unexpected(cur_guard.error());
    }
    auto cur_node = parse_node(cur_id, cur_guard->const_data());
    if (!cur_node) {
        return std::unexpected(cur_node.error());
    }

    while (!cur_node->is_leaf) {
        auto it = std::upper_bound(
            cur_node->internal_keys.begin(), cur_node->internal_keys.end(), target,
            [](const CompositeKey& t, const CompositeKey& sep) {
                return compare_composite(t, sep) < 0;
            });
        const std::size_t child_idx =
            static_cast<std::size_t>(std::distance(cur_node->internal_keys.begin(), it));
        if (child_idx >= cur_node->children.size()) {
            return make_error(ErrorCode::CorruptPage,
                              "Internal B+ Tree node child index out of bounds");
        }
        const PageID child_id = cur_node->children[child_idx];
        auto child_guard = buffer_pool_->fetch_page_write(child_id);
        if (!child_guard) {
            return std::unexpected(child_guard.error());
        }
        auto child_node = parse_node(child_id, child_guard->const_data());
        if (!child_node) {
            return std::unexpected(child_node.error());
        }

        held_latches.emplace(cur_id, std::move(*cur_guard));
        if (is_safe_for_remove(*child_node)) {
            held_latches.clear();
        }
        cur_id = child_id;
        cur_guard = std::move(*child_guard);
        cur_node = std::move(*child_node);
    }

    held_latches.emplace(cur_id, std::move(*cur_guard));
    Node& leaf = *cur_node;

    auto it = std::lower_bound(
        leaf.leaf_entries.begin(), leaf.leaf_entries.end(), target,
        [](const IndexEntry& e, const CompositeKey& t) {
            return compare_composite(CompositeKey{e.key, e.rid}, t) < 0;
        });

    if (it == leaf.leaf_entries.end() ||
        compare_composite(CompositeKey{it->key, it->rid}, target) != 0) {
        return false;
    }

    leaf.leaf_entries.erase(it);
    if (!node_underflows(leaf)) {
        if (auto lh = held_latches.find(leaf.page_id); lh != held_latches.end()) {
            if (auto res = write_leaf_physiological(leaf, lh->second, txn, /*is_insert=*/false,
                                                    key, rid);
                !res) {
                return std::unexpected(res.error());
            }
            return true;
        }
    }
    if (auto res = write_node(leaf, txn, &held_latches); !res) {
        return std::unexpected(res.error());
    }

    if (node_underflows(leaf)) {
        if (auto res = handle_underflow(leaf, txn, &held_latches); !res) {
            return std::unexpected(res.error());
        }
    }
    return true;
}

Result<void> BPlusTree::handle_underflow(
    Node& node, transaction::Transaction* txn,
    std::unordered_map<PageID, storage::WritePageGuard>* held_latches)
{
    if (node.parent_page_id == INVALID_PAGE_ID) {
        // Root collapse: if internal root has 0 keys and 1 child, promote child.
        if (!node.is_leaf && node.internal_keys.empty() && node.children.size() == 1) {
            const PageID new_root_id = node.children.front();
            if (auto res = update_parent_pointer(new_root_id, INVALID_PAGE_ID, txn, held_latches);
                !res) {
                return res;
            }
            return set_root(new_root_id);
        }
        return {};
    }

    Node parent{};
    if (held_latches != nullptr) {
        if (auto it = held_latches->find(node.parent_page_id); it != held_latches->end()) {
            auto parsed = parse_node(node.parent_page_id, it->second.const_data());
            if (!parsed) return std::unexpected(parsed.error());
            parent = std::move(*parsed);
        } else {
            auto r = read_node(node.parent_page_id);
            if (!r) return std::unexpected(r.error());
            parent = std::move(*r);
        }
    } else {
        auto r = read_node(node.parent_page_id);
        if (!r) return std::unexpected(r.error());
        parent = std::move(*r);
    }

    auto child_it = std::find(parent.children.begin(), parent.children.end(), node.page_id);
    if (child_it == parent.children.end()) {
        return make_error(ErrorCode::CorruptPage, "Underflowing node missing from parent");
    }
    const std::size_t idx =
        static_cast<std::size_t>(std::distance(parent.children.begin(), child_it));

    // 1. Try borrowing from left sibling.
    if (idx > 0) {
        auto left_res = read_node(parent.children[idx - 1]);
        if (!left_res) {
            return std::unexpected(left_res.error());
        }
        Node& left = *left_res;
        if (can_borrow_from(left)) {
            if (node.is_leaf) {
                const IndexEntry& candidate = left.leaf_entries.back();
                const std::size_t added = serialized_value_size(candidate.key) + 6;
                if (node_payload_size(node) + added <= MAX_PAYLOAD_BYTES) {
                    IndexEntry borrowed = candidate;
                    left.leaf_entries.pop_back();
                    node.leaf_entries.insert(node.leaf_entries.begin(), borrowed);
                    parent.internal_keys[idx - 1] = CompositeKey{borrowed.key, borrowed.rid};
                    if (auto r = write_node(left, txn, held_latches); !r) return r;
                    if (auto r = write_node(node, txn, held_latches); !r) return r;
                    return write_node(parent, txn, held_latches);
                }
            } else {
                const CompositeKey& sep = parent.internal_keys[idx - 1];
                const std::size_t added = serialized_value_size(sep.key) + 6 + 4;
                if (node_payload_size(node) + added <= MAX_PAYLOAD_BYTES) {
                    CompositeKey sep_copy = sep;
                    CompositeKey promoted = left.internal_keys.back();
                    PageID moved_child = left.children.back();
                    left.internal_keys.pop_back();
                    left.children.pop_back();

                    node.internal_keys.insert(node.internal_keys.begin(), sep_copy);
                    node.children.insert(node.children.begin(), moved_child);
                    parent.internal_keys[idx - 1] = promoted;

                    if (auto r = write_node(left, txn, held_latches); !r) return r;
                    if (auto r = write_node(node, txn, held_latches); !r) return r;
                    if (auto r = write_node(parent, txn, held_latches); !r) return r;
                    return update_parent_pointer(moved_child, node.page_id, txn, held_latches);
                }
            }
        }
    }

    // 2. Try borrowing from right sibling.
    if (idx + 1 < parent.children.size()) {
        auto right_res = read_node(parent.children[idx + 1]);
        if (!right_res) {
            return std::unexpected(right_res.error());
        }
        Node& right = *right_res;
        if (can_borrow_from(right)) {
            if (node.is_leaf) {
                const IndexEntry& candidate = right.leaf_entries.front();
                const std::size_t added = serialized_value_size(candidate.key) + 6;
                if (node_payload_size(node) + added <= MAX_PAYLOAD_BYTES) {
                    IndexEntry borrowed = candidate;
                    right.leaf_entries.erase(right.leaf_entries.begin());
                    node.leaf_entries.push_back(borrowed);
                    parent.internal_keys[idx] = CompositeKey{
                        right.leaf_entries.front().key, right.leaf_entries.front().rid};
                    if (auto r = write_node(node, txn, held_latches); !r) return r;
                    if (auto r = write_node(right, txn, held_latches); !r) return r;
                    return write_node(parent, txn, held_latches);
                }
            } else {
                const CompositeKey& sep = parent.internal_keys[idx];
                const std::size_t added = serialized_value_size(sep.key) + 6 + 4;
                if (node_payload_size(node) + added <= MAX_PAYLOAD_BYTES) {
                    CompositeKey sep_copy = sep;
                    CompositeKey promoted = right.internal_keys.front();
                    PageID moved_child = right.children.front();
                    right.internal_keys.erase(right.internal_keys.begin());
                    right.children.erase(right.children.begin());

                    node.internal_keys.push_back(sep_copy);
                    node.children.push_back(moved_child);
                    parent.internal_keys[idx] = promoted;

                    if (auto r = write_node(node, txn, held_latches); !r) return r;
                    if (auto r = write_node(right, txn, held_latches); !r) return r;
                    if (auto r = write_node(parent, txn, held_latches); !r) return r;
                    return update_parent_pointer(moved_child, node.page_id, txn, held_latches);
                }
            }
        }
    }

    // 3. Merge with left sibling if possible, else right sibling.
    if (idx > 0) {
        auto left_res = read_node(parent.children[idx - 1]);
        if (!left_res) {
            return std::unexpected(left_res.error());
        }
        Node& left = *left_res;
        const CompositeKey& sep = parent.internal_keys[idx - 1];
        if (can_merge(left, node, node.is_leaf ? nullptr : &sep)) {
            if (node.is_leaf) {
                left.leaf_entries.insert(left.leaf_entries.end(), node.leaf_entries.begin(),
                                         node.leaf_entries.end());
                left.next_page_id = node.next_page_id;
                if (node.next_page_id != INVALID_PAGE_ID) {
                    auto next_leaf = read_node(node.next_page_id);
                    if (!next_leaf) {
                        return std::unexpected(next_leaf.error());
                    }
                    next_leaf->prev_page_id = left.page_id;
                    if (auto r = write_node(*next_leaf, txn, held_latches); !r) return r;
                }
            } else {
                left.internal_keys.push_back(sep);
                left.internal_keys.insert(left.internal_keys.end(), node.internal_keys.begin(),
                                          node.internal_keys.end());
                left.children.insert(left.children.end(), node.children.begin(),
                                     node.children.end());
                for (PageID child_id : node.children) {
                    if (auto r = update_parent_pointer(child_id, left.page_id, txn, held_latches);
                        !r) {
                        return r;
                    }
                }
            }

            parent.internal_keys.erase(parent.internal_keys.begin() +
                                       static_cast<std::ptrdiff_t>(idx - 1));
            parent.children.erase(parent.children.begin() + static_cast<std::ptrdiff_t>(idx));

            if (auto r = write_node(left, txn, held_latches); !r) return r;
            if (auto r = write_node(parent, txn, held_latches); !r) return r;

            if (parent.parent_page_id == INVALID_PAGE_ID || node_underflows(parent)) {
                return handle_underflow(parent, txn, held_latches);
            }
            return {};
        }
    }

    if (idx + 1 < parent.children.size()) {
        auto right_res = read_node(parent.children[idx + 1]);
        if (!right_res) {
            return std::unexpected(right_res.error());
        }
        Node& right = *right_res;
        const CompositeKey& sep = parent.internal_keys[idx];
        if (can_merge(node, right, node.is_leaf ? nullptr : &sep)) {
            if (node.is_leaf) {
                node.leaf_entries.insert(node.leaf_entries.end(), right.leaf_entries.begin(),
                                         right.leaf_entries.end());
                node.next_page_id = right.next_page_id;
                if (right.next_page_id != INVALID_PAGE_ID) {
                    auto next_leaf = read_node(right.next_page_id);
                    if (!next_leaf) {
                        return std::unexpected(next_leaf.error());
                    }
                    next_leaf->prev_page_id = node.page_id;
                    if (auto r = write_node(*next_leaf, txn, held_latches); !r) return r;
                }
            } else {
                node.internal_keys.push_back(sep);
                node.internal_keys.insert(node.internal_keys.end(), right.internal_keys.begin(),
                                          right.internal_keys.end());
                node.children.insert(node.children.end(), right.children.begin(),
                                     right.children.end());
                for (PageID child_id : right.children) {
                    if (auto r = update_parent_pointer(child_id, node.page_id, txn, held_latches);
                        !r) {
                        return r;
                    }
                }
            }

            parent.internal_keys.erase(parent.internal_keys.begin() +
                                       static_cast<std::ptrdiff_t>(idx));
            parent.children.erase(parent.children.begin() + static_cast<std::ptrdiff_t>(idx + 1));

            // Mark detached right sibling invalid so concurrent optimistic passes
            // cannot mistake the orphaned page for a live leaf.
            right.is_leaf = false;
            right.leaf_entries.clear();
            right.internal_keys.clear();
            right.children.clear();
            right.next_page_id = INVALID_PAGE_ID;
            right.prev_page_id = INVALID_PAGE_ID;

            if (auto r = write_node(right, txn, held_latches); !r) return r;
            if (auto r = write_node(node, txn, held_latches); !r) return r;
            if (auto r = write_node(parent, txn, held_latches); !r) return r;

            if (parent.parent_page_id == INVALID_PAGE_ID || node_underflows(parent)) {
                return handle_underflow(parent, txn, held_latches);
            }
            return {};
        }
    }

    // Variable-length key edge case where neither borrow nor merge fits without overflowing:
    // keeping a sparse node is structurally valid for B+ Trees.
    return {};
}

// ---- Range Scan Iterator ----

BPlusTree::RangeIterator::RangeIterator(const BPlusTree* tree, PageID start_leaf,
                                        std::optional<Value> low, std::optional<Value> high,
                                        bool low_inclusive, bool high_inclusive,
                                        std::optional<Error> init_error, bool descending)
    : tree_(tree)
    , current_leaf_(start_leaf)
    , low_(std::move(low))
    , high_(std::move(high))
    , low_inclusive_(low_inclusive)
    , high_inclusive_(high_inclusive)
    , descending_(descending)
    , done_(start_leaf == INVALID_PAGE_ID && !init_error.has_value())
    , init_error_(std::move(init_error))
{}

Result<void> BPlusTree::RangeIterator::load_leaf(PageID page_id)
{
    if (page_id == INVALID_PAGE_ID) {
        done_ = true;
        current_entries_.clear();
        current_index_ = 0;
        return {};
    }
    if (!visited_leaves_.insert(page_id).second) {
        done_ = true;
        return make_error(ErrorCode::CorruptPage, "Cycle detected in B+ Tree leaf chain");
    }
    auto guard = tree_->buffer_pool_->fetch_page_read(page_id);
    if (!guard) {
        done_ = true;
        return std::unexpected(guard.error());
    }
    const auto page = guard->data();
    uint16_t mode = 0;
    uint16_t kc = 0;
    DataType ktype = DataType::INT64;
    bool is_leaf = false;
    if (auto v = validate_raw_header(page_id, page, mode, kc, ktype, is_leaf); !v) {
        done_ = true;
        return std::unexpected(v.error());
    }
    if (!is_leaf) {
        done_ = true;
        return make_error(ErrorCode::CorruptPage,
                          "Non-leaf page encountered in B+ Tree leaf chain");
    }
    current_leaf_ = page_id;
    next_leaf_ = raw_u32(page.data() + kHdrNextId);
    prev_leaf_ = raw_u32(page.data() + kHdrPrevId);
    current_entries_.clear();
    if (mode == kFlagPackedFixed) {
        if (current_entries_.capacity() < kc) current_entries_.reserve(kc);
        for (uint16_t i = 0; i < kc; ++i) {
            const std::byte* ep = page.data() + kBTreeHdrSize + i * kPackedLeafEntry;
            current_entries_.push_back(
                IndexEntry{decode_fixed_key8(raw_u64(ep), ktype), raw_rid(ep + 8)});
        }
    } else if (mode == kFlagSlotted) {
        if (current_entries_.capacity() < kc) current_entries_.reserve(kc);
        for (uint16_t i = 0; i < kc; ++i) {
            auto e = raw_leaf_decode_at(page, mode, ktype, i);
            if (!e) {
                done_ = true;
                return std::unexpected(e.error());
            }
            current_entries_.push_back(std::move(*e));
        }
    } else {
        auto leaf = tree_->parse_node(page_id, page);
        if (!leaf) {
            done_ = true;
            return std::unexpected(leaf.error());
        }
        current_entries_ = std::move(leaf->leaf_entries);
    }
    current_index_ = descending_ ? current_entries_.size() : 0;
    return {};
}

Result<std::optional<IndexEntry>> BPlusTree::RangeIterator::next()
{
    if (init_error_.has_value()) {
        Error err = std::move(*init_error_);
        init_error_.reset();
        done_ = true;
        return std::unexpected(std::move(err));
    }
    if (done_ || tree_ == nullptr) {
        return std::nullopt;
    }

    if (!initialized_) {
        initialized_ = true;
        if (auto res = load_leaf(current_leaf_); !res) {
            return std::unexpected(res.error());
        }
        if (descending_) {
            if (high_.has_value()) {
                auto it = std::upper_bound(
                    current_entries_.begin(), current_entries_.end(), *high_,
                    [](const Value& bound, const IndexEntry& e) {
                        return compare_keys(bound, e.key) < 0;
                    });
                current_index_ =
                    static_cast<std::size_t>(std::distance(current_entries_.begin(), it));
            } else {
                current_index_ = current_entries_.size();
            }
        } else if (low_.has_value()) {
            // Fast-forward within the starting leaf via binary search.
            auto it = std::lower_bound(
                current_entries_.begin(), current_entries_.end(), *low_,
                [](const IndexEntry& e, const Value& bound) {
                    return compare_keys(e.key, bound) < 0;
                });
            current_index_ =
                static_cast<std::size_t>(std::distance(current_entries_.begin(), it));
        }
    }

    while (!done_) {
        if (descending_) {
            while (current_index_ > 0) {
                const IndexEntry& entry = current_entries_[--current_index_];
                if (high_.has_value()) {
                    const int cmp_high = compare_keys(entry.key, *high_);
                    if (cmp_high > 0 || (!high_inclusive_ && cmp_high == 0)) {
                        continue;
                    }
                }
                if (low_.has_value()) {
                    const int cmp_low = compare_keys(entry.key, *low_);
                    if (cmp_low < 0 || (!low_inclusive_ && cmp_low == 0)) {
                        done_ = true;
                        return std::nullopt;
                    }
                }
                return entry;
            }
            if (prev_leaf_ == INVALID_PAGE_ID) {
                done_ = true;
                return std::nullopt;
            }
            if (auto res = load_leaf(prev_leaf_); !res) {
                return std::unexpected(res.error());
            }
        } else {
            while (current_index_ < current_entries_.size()) {
                const IndexEntry& entry = current_entries_[current_index_++];
                if (low_.has_value()) {
                    const int cmp_low = compare_keys(entry.key, *low_);
                    if (cmp_low < 0 || (!low_inclusive_ && cmp_low == 0)) {
                        continue;
                    }
                }
                if (high_.has_value()) {
                    const int cmp_high = compare_keys(entry.key, *high_);
                    if (cmp_high > 0 || (!high_inclusive_ && cmp_high == 0)) {
                        done_ = true;
                        return std::nullopt;
                    }
                }
                return entry;
            }
            if (next_leaf_ == INVALID_PAGE_ID) {
                done_ = true;
                return std::nullopt;
            }
            if (auto res = load_leaf(next_leaf_); !res) {
                return std::unexpected(res.error());
            }
        }
    }
    return std::nullopt;
}

BPlusTree::RangeIterator BPlusTree::range_scan(std::optional<Value> low, std::optional<Value> high,
                                               bool low_inclusive, bool high_inclusive,
                                               bool descending) const
{
    PageID start_leaf = INVALID_PAGE_ID;
    std::optional<Error> init_error;
    if (descending) {
        if (high.has_value()) {
            auto res = find_leaf_page(
                CompositeKey{*high, RID{std::numeric_limits<PageID>::max(),
                                        std::numeric_limits<SlotID>::max()}});
            if (res) {
                start_leaf = *res;
            } else {
                init_error = res.error();
            }
        } else {
            auto res = find_rightmost_leaf();
            if (res) {
                start_leaf = *res;
            } else {
                init_error = res.error();
            }
        }
    } else if (low.has_value()) {
        auto res = find_leaf_page(CompositeKey{*low, RID{0, 0}});
        if (res) {
            start_leaf = *res;
        } else {
            init_error = res.error();
        }
    } else {
        auto res = find_leftmost_leaf();
        if (res) {
            start_leaf = *res;
        } else {
            init_error = res.error();
        }
    }
    return RangeIterator(this, start_leaf, std::move(low), std::move(high), low_inclusive,
                         high_inclusive, std::move(init_error), descending);
}

Result<std::size_t> BPlusTree::count_entries() const
{
    std::size_t count = 0;
    auto it = range_scan();
    while (true) {
        auto item = it.next();
        if (!item) {
            return std::unexpected(item.error());
        }
        if (!item->has_value()) {
            break;
        }
        ++count;
    }
    return count;
}

Result<std::vector<PageID>> BPlusTree::collect_all_pages() const
{
    std::shared_lock<std::shared_mutex> tree_lk(*tree_latch_);
    std::vector<PageID> pages;
    if (root_page_id_ == INVALID_PAGE_ID) {
        return pages;
    }
    std::unordered_set<PageID> visited;
    std::vector<PageID> stack{root_page_id_};
    while (!stack.empty()) {
        const PageID pid = stack.back();
        stack.pop_back();
        if (pid == INVALID_PAGE_ID || !visited.insert(pid).second) {
            continue;
        }
        pages.push_back(pid);
        auto node = read_node(pid);
        if (!node) {
            return std::unexpected(node.error());
        }
        if (!node->is_leaf) {
            for (PageID child : node->children) {
                if (child != INVALID_PAGE_ID) {
                    stack.push_back(child);
                }
            }
        }
    }
    return pages;
}

Result<void> BPlusTree::apply_leaf_insert(std::span<std::byte, PAGE_SIZE> page_bytes,
                                          std::span<const std::byte> entry_bytes)
{
    BinaryReader er(entry_bytes);
    auto key = er.read_value();
    auto rid = er.read_rid();
    if (!key || !rid) {
        return make_error(ErrorCode::CorruptPage, "Corrupt physiological B+ Tree insert record");
    }

    const PageID pid = raw_u32(page_bytes.data() + kHdrPageId);
    uint16_t mode = 0;
    uint16_t kc = 0;
    DataType ktype = DataType::INT64;
    bool is_leaf = false;
    if (auto v = validate_raw_header(pid, page_bytes, mode, kc, ktype, is_leaf); !v) {
        return std::unexpected(v.error());
    }
    if (!is_leaf) {
        return make_error(ErrorCode::CorruptPage, "Physiological B+ Tree insert on non-leaf page");
    }

    if (mode == kFlagPackedFixed) {
        uint64_t packed_key = 0;
        if (encode_fixed_key8(*key, ktype, packed_key) &&
            kBTreeHdrSize + (static_cast<std::size_t>(kc) + 1U) * kPackedLeafEntry <= PAGE_SIZE) {
            const uint16_t pos =
                raw_leaf_lower_bound_composite(page_bytes, mode, ktype, kc, *key, *rid);
            if (pos == kc ||
                raw_leaf_compare_composite_at(page_bytes, mode, ktype, pos, *key, *rid) != 0) {
                std::byte* dst =
                    page_bytes.data() + kBTreeHdrSize + static_cast<std::size_t>(pos) * kPackedLeafEntry;
                if (pos < kc) {
                    std::memmove(dst + kPackedLeafEntry, dst,
                                 static_cast<std::size_t>(kc - pos) * kPackedLeafEntry);
                }
                put_u64(dst, packed_key);
                put_rid(dst + 8, *rid);
                put_u16(page_bytes.data() + kHdrKeyCount, static_cast<uint16_t>(kc + 1U));
            }
            return {};
        }
    } else if (mode == kFlagSlotted) {
        const uint16_t pos =
            raw_leaf_lower_bound_composite(page_bytes, mode, ktype, kc, *key, *rid);
        if (pos == kc ||
            raw_leaf_compare_composite_at(page_bytes, mode, ktype, pos, *key, *rid) != 0) {
            if (slotted_leaf_has_space(page_bytes, kc, entry_bytes.size())) {
                return slotted_leaf_insert_at(page_bytes, kc, pos, entry_bytes);
            }
        } else {
            return {};
        }
    }

    // Fallback for legacy v1/v2 pages or type-mismatch upgrade.
    BPlusTree helper(nullptr, pid, ktype);
    auto node_res = helper.parse_node(pid, page_bytes);
    if (!node_res) {
        return std::unexpected(node_res.error());
    }
    Node& leaf = *node_res;
    const CompositeKey target{*key, *rid};
    auto pos = std::lower_bound(
        leaf.leaf_entries.begin(), leaf.leaf_entries.end(), target,
        [](const IndexEntry& e, const CompositeKey& t) {
            return compare_composite(CompositeKey{e.key, e.rid}, t) < 0;
        });
    if (pos == leaf.leaf_entries.end() ||
        compare_composite(CompositeKey{pos->key, pos->rid}, target) != 0) {
        leaf.leaf_entries.insert(pos, IndexEntry{std::move(*key), *rid});
    }
    const LSN existing_lsn = raw_u64(page_bytes.data() + kHdrLsn);
    std::memset(page_bytes.data(), 0, PAGE_SIZE);
    BinaryWriter w(page_bytes);
    if (auto r = w.write_u64(existing_lsn); !r) return r;
    if (auto r = w.write_u32(leaf.page_id); !r) return r;
    if (auto r = w.write_u32(leaf.parent_page_id); !r) return r;
    if (auto r = w.write_u32(leaf.next_page_id); !r) return r;
    if (auto r = w.write_u32(leaf.prev_page_id); !r) return r;
    if (auto r = w.write_u16(1U); !r) return r;
    if (auto r = w.write_u16(static_cast<uint16_t>(leaf.leaf_entries.size())); !r) return r;
    if (auto r = w.write_u8(static_cast<uint8_t>(leaf.key_type)); !r) return r;
    if (auto r = w.write_u8(leaf.is_unique ? 1U : 0U); !r) return r;
    if (auto r = w.write_u16(0U); !r) return r;
    for (const auto& entry : leaf.leaf_entries) {
        if (auto r = w.write_value(entry.key); !r) return r;
        if (auto r = w.write_rid(entry.rid); !r) return r;
    }
    return {};
}

Result<void> BPlusTree::apply_leaf_delete(std::span<std::byte, PAGE_SIZE> page_bytes,
                                          std::span<const std::byte> entry_bytes)
{
    BinaryReader er(entry_bytes);
    auto key = er.read_value();
    auto rid = er.read_rid();
    if (!key || !rid) {
        return make_error(ErrorCode::CorruptPage, "Corrupt physiological B+ Tree delete record");
    }

    const PageID pid = raw_u32(page_bytes.data() + kHdrPageId);
    uint16_t mode = 0;
    uint16_t kc = 0;
    DataType ktype = DataType::INT64;
    bool is_leaf = false;
    if (auto v = validate_raw_header(pid, page_bytes, mode, kc, ktype, is_leaf); !v) {
        return std::unexpected(v.error());
    }
    if (!is_leaf) {
        return make_error(ErrorCode::CorruptPage, "Physiological B+ Tree delete on non-leaf page");
    }

    if (mode == kFlagPackedFixed) {
        const uint16_t pos =
            raw_leaf_lower_bound_composite(page_bytes, mode, ktype, kc, *key, *rid);
        if (pos < kc &&
            raw_leaf_compare_composite_at(page_bytes, mode, ktype, pos, *key, *rid) == 0) {
            std::byte* dst =
                page_bytes.data() + kBTreeHdrSize + static_cast<std::size_t>(pos) * kPackedLeafEntry;
            if (pos + 1U < kc) {
                std::memmove(dst, dst + kPackedLeafEntry,
                             static_cast<std::size_t>(kc - pos - 1U) * kPackedLeafEntry);
            }
            put_u16(page_bytes.data() + kHdrKeyCount, static_cast<uint16_t>(kc - 1U));
        }
        return {};
    }
    if (mode == kFlagSlotted) {
        const uint16_t pos =
            raw_leaf_lower_bound_composite(page_bytes, mode, ktype, kc, *key, *rid);
        if (pos < kc &&
            raw_leaf_compare_composite_at(page_bytes, mode, ktype, pos, *key, *rid) == 0) {
            slotted_leaf_delete_at(page_bytes, kc, pos);
        }
        return {};
    }

    // Legacy v1/v2 fallback
    BPlusTree helper(nullptr, pid, ktype);
    auto node_res = helper.parse_node(pid, page_bytes);
    if (!node_res) {
        return std::unexpected(node_res.error());
    }
    Node& leaf = *node_res;
    const CompositeKey target{*key, *rid};
    auto pos = std::lower_bound(
        leaf.leaf_entries.begin(), leaf.leaf_entries.end(), target,
        [](const IndexEntry& e, const CompositeKey& t) {
            return compare_composite(CompositeKey{e.key, e.rid}, t) < 0;
        });
    if (pos != leaf.leaf_entries.end() &&
        compare_composite(CompositeKey{pos->key, pos->rid}, target) == 0) {
        leaf.leaf_entries.erase(pos);
    }
    const LSN existing_lsn = raw_u64(page_bytes.data() + kHdrLsn);
    std::memset(page_bytes.data(), 0, PAGE_SIZE);
    BinaryWriter w(page_bytes);
    if (auto r = w.write_u64(existing_lsn); !r) return r;
    if (auto r = w.write_u32(leaf.page_id); !r) return r;
    if (auto r = w.write_u32(leaf.parent_page_id); !r) return r;
    if (auto r = w.write_u32(leaf.next_page_id); !r) return r;
    if (auto r = w.write_u32(leaf.prev_page_id); !r) return r;
    if (auto r = w.write_u16(1U); !r) return r;
    if (auto r = w.write_u16(static_cast<uint16_t>(leaf.leaf_entries.size())); !r) return r;
    if (auto r = w.write_u8(static_cast<uint8_t>(leaf.key_type)); !r) return r;
    if (auto r = w.write_u8(leaf.is_unique ? 1U : 0U); !r) return r;
    if (auto r = w.write_u16(0U); !r) return r;
    for (const auto& entry : leaf.leaf_entries) {
        if (auto r = w.write_value(entry.key); !r) return r;
        if (auto r = w.write_rid(entry.rid); !r) return r;
    }
    return {};
}

} // namespace tinydb::index
