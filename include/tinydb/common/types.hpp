#pragma once

#include <compare>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace tinydb {

using PageID = uint32_t;
using FrameID = uint32_t;
using LSN = uint64_t;
using TxnID = uint64_t;
using SlotID = uint16_t;

inline constexpr PageID INVALID_PAGE_ID = std::numeric_limits<PageID>::max();
inline constexpr LSN INVALID_LSN = 0;
inline constexpr TxnID INVALID_TXN_ID = 0;
inline constexpr SlotID INVALID_SLOT_ID = std::numeric_limits<SlotID>::max();

struct RID {
    PageID page_id{INVALID_PAGE_ID};
    SlotID slot_id{0};

    [[nodiscard]] constexpr bool is_valid() const noexcept
    {
        return page_id != INVALID_PAGE_ID && slot_id != INVALID_SLOT_ID;
    }

    constexpr auto operator<=>(const RID&) const = default;
};

enum class DataType : uint8_t {
    NULL_TYPE = 0,
    INT64 = 1,
    DOUBLE = 2,
    VARCHAR = 3,
    BOOL = 4,
};

using Value = std::variant<std::monostate, int64_t, double, std::string, bool>;
using Tuple = std::vector<Value>;

[[nodiscard]] DataType value_type(const Value& value) noexcept;
[[nodiscard]] bool is_null(const Value& value) noexcept;
[[nodiscard]] std::string value_to_string(const Value& value);
[[nodiscard]] std::string_view data_type_to_string(DataType type) noexcept;

// SQL-style comparison: returns std::nullopt if either operand is NULL or types are incompatible.
// Supports INT64 <-> DOUBLE numeric promotion.
[[nodiscard]] std::optional<int> compare_values(const Value& lhs, const Value& rhs) noexcept;

// Strict total ordering for B+ Tree keys and ORDER BY (NULL sorts before non-NULL).
[[nodiscard]] int compare_keys(const Value& lhs, const Value& rhs) noexcept;

// Checks whether a Value can be stored in a column of target DataType (with optional INT64->DOUBLE coercion).
[[nodiscard]] std::optional<Value> coerce_value(const Value& value, DataType target_type);

} // namespace tinydb
