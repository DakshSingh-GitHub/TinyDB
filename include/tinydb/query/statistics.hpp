#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "tinydb/common/types.hpp"

namespace tinydb::query {

inline constexpr std::size_t MAX_HISTOGRAM_BUCKETS = 64;

struct ColumnStats {
    std::string column_name;
    uint64_t null_count{0};
    uint64_t ndv{0}; // distinct non-null values
    std::optional<Value> min_val;
    std::optional<Value> max_val;
    // Equi-depth bucket upper bounds (sorted ascending; size <= MAX_HISTOGRAM_BUCKETS).
    // Empty for BLOB/JSON/BOOL or when ndv == 0.
    std::vector<Value> histogram_bounds;
};

struct TableStats {
    std::string table_name; // lowercase
    uint64_t row_count{0};
    uint64_t page_count{0};
    int64_t analyzed_at_micros{0};
    std::unordered_map<std::string, ColumnStats> columns; // key: lowercase column_name
};

class StatsCatalog {
public:
    [[nodiscard]] std::optional<TableStats> get_table_stats(std::string_view table_name) const;
    void put_table_stats(TableStats stats);
    void erase_table_stats(std::string_view table_name);
    void clear();

    [[nodiscard]] static std::string encode_histogram_json(const std::vector<Value>& bounds);
    [[nodiscard]] static std::vector<Value> decode_histogram_json(std::string_view json,
                                                                  DataType col_type);

private:
    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, TableStats> tables_;
};

} // namespace tinydb::query
