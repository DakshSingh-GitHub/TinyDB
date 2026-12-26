#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/query/ast.hpp"
#include "tinydb/query/catalog.hpp"
#include "tinydb/query/executor.hpp"

namespace tinydb::query {

inline constexpr std::size_t VECTOR_BATCH_SIZE = 1024;

struct ColumnVector {
    DataType type{DataType::NULL_TYPE};
    std::vector<uint8_t> validity;         // 1 = non-null, 0 = null
    std::vector<int64_t> int_data;         // INT64, TIMESTAMP, DATE, BOOL (0/1)
    std::vector<double> dbl_data;          // DOUBLE
    std::vector<std::string_view> str_views; // VARCHAR, JSON, BLOB (backed by batch arena)

    void reset(DataType t, std::size_t cap = VECTOR_BATCH_SIZE);
};

struct SelectionVector {
    std::array<uint16_t, VECTOR_BATCH_SIZE> indices{};
    uint16_t count{0};
    bool is_identity{true};
};

struct ColumnBatch {
    std::vector<ColumnVector> columns;
    SelectionVector sel;
    std::size_t row_count{0};
    std::vector<std::byte> string_arena; // reset per batch; zero per-string mallocs!

    void clear() noexcept;
};

// Attempts to execute an eligible single-table sequential-scan SELECT query
// using the vectorized ColumnBatch pipeline.
// Returns std::nullopt if the query is not eligible (caller falls back to Volcano).
// Returns an error Result only on runtime errors (e.g. INT64 SUM overflow, IO error).
[[nodiscard]] std::optional<Result<QueryResult>> try_execute_vectorized(
    const SelectStmt& stmt, ExecutionContext ctx, std::shared_ptr<const TableInfo> table,
    const std::vector<Value>* params);

} // namespace tinydb::query
