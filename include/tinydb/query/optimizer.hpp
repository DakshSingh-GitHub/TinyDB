#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "tinydb/common/types.hpp"
#include "tinydb/query/ast.hpp"
#include "tinydb/query/catalog.hpp"
#include "tinydb/query/statistics.hpp"

namespace tinydb::query {

struct CostConstants {
    static constexpr double SEQ_PAGE_COST = 1.0;
    static constexpr double RANDOM_PAGE_COST = 4.0;
    static constexpr double CPU_TUPLE_COST = 0.01;
    static constexpr double CPU_INDEX_TUPLE_COST = 0.005;
    static constexpr double CPU_OPERATOR_COST = 0.0025;
    static constexpr double HASH_BUILD_COST = 0.015;
    static constexpr double HASH_PROBE_COST = 0.005;
    static constexpr double DEFAULT_ROW_COUNT = 1000.0;
    static constexpr double DEFAULT_PAGE_COUNT = 10.0;
    static constexpr double DEFAULT_NDV = 100.0;
};

struct CostEstimate {
    double startup_cost{0.0};
    double total_cost{0.0};
    double estimated_rows{1.0};
};

enum class ScanStrategy : uint8_t {
    SEQ_SCAN = 0,
    INDEX_SCAN = 1,
    INDEX_ONLY_SCAN = 2,
};

struct IndexRangeBounds {
    IndexInfo index;
    std::optional<Value> low;
    std::optional<Value> high;
    bool low_inclusive{true};
    bool high_inclusive{true};
    bool matched_eq{false};
};

struct ScanPlanChoice {
    ScanStrategy strategy{ScanStrategy::SEQ_SCAN};
    std::optional<IndexInfo> index;
    std::optional<Value> low;
    std::optional<Value> high;
    bool low_inclusive{true};
    bool high_inclusive{true};
    bool descending{false};
    bool order_by_satisfied{false};
    CostEstimate cost;
};

enum class JoinStrategy : uint8_t {
    HASH_JOIN = 0,
    NESTED_LOOP_JOIN = 1,
};

struct JoinPlanChoice {
    JoinStrategy strategy{JoinStrategy::NESTED_LOOP_JOIN};
    bool swap_build_probe{false}; // true => build hash table on left instead of right (INNER only)
    const Expr* left_key{nullptr};
    const Expr* right_key{nullptr};
    CostEstimate cost;
};

struct JoinNode {
    std::size_t original_index{0};
    double estimated_rows{CostConstants::DEFAULT_ROW_COUNT};
    double scan_cost{CostConstants::DEFAULT_PAGE_COUNT * CostConstants::SEQ_PAGE_COST};
};

struct JoinEdge {
    std::size_t left_node{0};  // index within block [0, N)
    std::size_t right_node{0}; // index within block [0, N)
    double selectivity{1.0 / CostConstants::DEFAULT_NDV};
    bool is_equi_join{false};
};

[[nodiscard]] std::optional<IndexRangeBounds> extract_index_bounds_for_index(
    const TableInfo* table, const IndexInfo& idx, const Expr* where_clause,
    const std::vector<Value>* params = nullptr);

[[nodiscard]] std::optional<IndexRangeBounds> extract_best_index_bounds(
    const TableInfo* table, const Expr* where_clause,
    const std::vector<Value>* params = nullptr);

class Optimizer {
public:
    explicit Optimizer(const StatsCatalog* stats) noexcept : stats_(stats) {}

    [[nodiscard]] double estimate_table_rows(const TableInfo& table) const noexcept;
    [[nodiscard]] double estimate_table_pages(const TableInfo& table) const noexcept;
    [[nodiscard]] double estimate_selectivity(const TableInfo& table, const Expr* predicate,
                                              const std::vector<Value>* params = nullptr) const;
    [[nodiscard]] double estimate_join_selectivity(const TableInfo& left_schema,
                                                   const Expr* left_key,
                                                   const TableInfo& right_schema,
                                                   const Expr* right_key) const;

    [[nodiscard]] ScanPlanChoice choose_scan(const TableInfo& table, const Expr* where_clause,
                                             const std::vector<SelectItem>* select_list,
                                             const std::vector<OrderByItem>* order_by,
                                             std::optional<uint64_t> limit, bool has_group_by,
                                             const std::vector<Value>* params = nullptr,
                                             bool has_distinct = false) const;

    [[nodiscard]] JoinPlanChoice choose_join(JoinType join_type, const TableInfo& left_schema,
                                             double left_rows, const TableInfo& right_schema,
                                             double right_rows, const Expr* on_condition) const;

    [[nodiscard]] std::vector<std::size_t> order_inner_joins_dp(
        const std::vector<JoinNode>& nodes, const std::vector<JoinEdge>& edges) const;

private:
    [[nodiscard]] const ColumnStats* find_col_stats(const TableStats* ts,
                                                    std::string_view col_name) const noexcept;
    [[nodiscard]] double estimate_col_eq_selectivity(const TableStats* ts,
                                                     std::string_view col_name,
                                                     const Value* literal) const noexcept;
    [[nodiscard]] double estimate_col_range_selectivity(const TableStats* ts,
                                                        std::string_view col_name,
                                                        BinaryOp op,
                                                        const Value& literal) const noexcept;

    const StatsCatalog* stats_{nullptr};
};

} // namespace tinydb::query
