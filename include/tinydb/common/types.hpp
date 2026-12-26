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
    BLOB = 5,
    TIMESTAMP = 6,
    DATE = 7,
    JSON = 8,
};

struct BlobValue {
    std::vector<uint8_t> data;
    auto operator<=>(const BlobValue&) const = default;
};

// Microseconds since 1970-01-01 00:00:00 UTC.
struct TimestampValue {
    int64_t micros_since_epoch{0};
    constexpr auto operator<=>(const TimestampValue&) const = default;
};

// Calendar days since 1970-01-01.
struct DateValue {
    int32_t days_since_epoch{0};
    constexpr auto operator<=>(const DateValue&) const = default;
};

// Validated UTF-8 JSON text.
struct JsonValue {
    std::string json;
    auto operator<=>(const JsonValue&) const = default;
};

using Value = std::variant<std::monostate, int64_t, double, std::string, bool, BlobValue,
                           TimestampValue, DateValue, JsonValue>;
using Tuple = std::vector<Value>;

[[nodiscard]] DataType value_type(const Value& value) noexcept;
[[nodiscard]] bool is_null(const Value& value) noexcept;
[[nodiscard]] std::string value_to_string(const Value& value);
[[nodiscard]] std::string_view data_type_to_string(DataType type) noexcept;

// Extended type parsing/formatting/validation helpers.
[[nodiscard]] std::optional<DateValue> parse_date(std::string_view text) noexcept;
[[nodiscard]] std::string format_date(DateValue date);
[[nodiscard]] std::optional<TimestampValue> parse_timestamp(std::string_view text) noexcept;
[[nodiscard]] std::string format_timestamp(TimestampValue ts);
[[nodiscard]] std::optional<BlobValue> parse_hex_blob(std::string_view hex);
[[nodiscard]] std::string format_hex_blob(const BlobValue& blob);
[[nodiscard]] bool is_valid_json(std::string_view text) noexcept;

// SQL-style comparison: returns std::nullopt if either operand is NULL or types are incompatible.
// Supports INT64 <-> DOUBLE numeric promotion and DATE <-> TIMESTAMP comparison.
[[nodiscard]] std::optional<int> compare_values(const Value& lhs, const Value& rhs) noexcept;

// Strict total ordering for B+ Tree keys and ORDER BY (NULL sorts before non-NULL).
[[nodiscard]] int compare_keys(const Value& lhs, const Value& rhs) noexcept;

// Checks whether a Value can be stored in a column of target DataType (with safe coercions).
[[nodiscard]] std::optional<Value> coerce_value(const Value& value, DataType target_type);

} // namespace tinydb
