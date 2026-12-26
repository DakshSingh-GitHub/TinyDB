#include "tinydb/query/vectorized.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>

#include "tinydb/common/config.hpp"
#include "tinydb/storage/slotted_page.hpp"
#include "tinydb/transaction/mvcc.hpp"

namespace tinydb::query {

void ColumnVector::reset(DataType t, std::size_t cap)
{
    type = t;
    validity.clear();
    if (validity.capacity() < cap) validity.reserve(cap);
    int_data.clear();
    dbl_data.clear();
    str_views.clear();
    switch (t) {
    case DataType::INT64:
    case DataType::TIMESTAMP:
    case DataType::DATE:
    case DataType::BOOL:
        if (int_data.capacity() < cap) int_data.reserve(cap);
        break;
    case DataType::DOUBLE:
        if (dbl_data.capacity() < cap) dbl_data.reserve(cap);
        break;
    case DataType::VARCHAR:
    case DataType::JSON:
    case DataType::NUMERIC:
    case DataType::UUID:
    case DataType::BLOB:
        if (str_views.capacity() < cap) str_views.reserve(cap);
        break;
    case DataType::NULL_TYPE:
        break;
    }
}

void ColumnBatch::clear() noexcept
{
    for (auto& col : columns) {
        col.validity.clear();
        col.int_data.clear();
        col.dbl_data.clear();
        col.str_views.clear();
    }
    sel.count = 0;
    sel.is_identity = true;
    row_count = 0;
    string_arena.clear();
}

namespace {

inline uint16_t rd_u16(const std::byte* p) noexcept
{
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    return v;
}

inline uint32_t rd_u32(const std::byte* p) noexcept
{
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    return v;
}

inline uint64_t rd_u64(const std::byte* p) noexcept
{
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    return v;
}

inline bool is_int_like_type(DataType t) noexcept
{
    return t == DataType::INT64 || t == DataType::TIMESTAMP || t == DataType::DATE ||
           t == DataType::BOOL;
}

inline bool is_str_like_type(DataType t) noexcept
{
    return t == DataType::VARCHAR || t == DataType::JSON || t == DataType::BLOB;
}

inline bool is_vectorizable_type(DataType t) noexcept
{
    return t == DataType::INT64 || t == DataType::DOUBLE || t == DataType::VARCHAR;
}

struct VecPredicate {
    std::size_t col_idx{0};     // index into table->columns
    std::size_t batch_col{0};   // index into ColumnBatch::columns
    DataType col_type{DataType::INT64};
    enum class Kind : uint8_t { EQ, NEQ, LT, LTE, GT, GTE, IS_NULL, IS_NOT_NULL };
    Kind kind{Kind::EQ};
    Value literal;
    bool lit_is_null{false};
};

bool is_lit_or_param(const Expr& e, const std::vector<Value>* params, Value& out)
{
    if (const auto* lit = std::get_if<LiteralExpr>(&e.node)) {
        out = lit->value;
        return true;
    }
    if (const auto* p = std::get_if<ParamExpr>(&e.node)) {
        if (params != nullptr && p->index < params->size()) {
            out = (*params)[p->index];
            return true;
        }
    }
    if (const auto* un = std::get_if<UnaryExpr>(&e.node)) {
        if (un->op == UnaryOp::NEGATE && un->operand != nullptr) {
            if (const auto* lit = std::get_if<LiteralExpr>(&un->operand->node)) {
                if (const auto* i = std::get_if<int64_t>(&lit->value)) {
                    if (*i == std::numeric_limits<int64_t>::min()) return false;
                    out = -(*i);
                    return true;
                }
                if (const auto* d = std::get_if<double>(&lit->value)) {
                    out = -(*d);
                    return true;
                }
            }
        }
    }
    return false;
}

VecPredicate::Kind flip_op(VecPredicate::Kind k) noexcept
{
    switch (k) {
    case VecPredicate::Kind::LT: return VecPredicate::Kind::GT;
    case VecPredicate::Kind::LTE: return VecPredicate::Kind::GTE;
    case VecPredicate::Kind::GT: return VecPredicate::Kind::LT;
    case VecPredicate::Kind::GTE: return VecPredicate::Kind::LTE;
    default: return k;
    }
}

bool extract_conjunctive_predicates(const Expr& expr, const TableInfo& table,
                                    const std::vector<Value>* params,
                                    std::vector<VecPredicate>& out)
{
    if (const auto* bin = std::get_if<BinaryExpr>(&expr.node)) {
        if (bin->op == BinaryOp::AND) {
            return bin->left && bin->right &&
                   extract_conjunctive_predicates(*bin->left, table, params, out) &&
                   extract_conjunctive_predicates(*bin->right, table, params, out);
        }
        VecPredicate::Kind kind{};
        switch (bin->op) {
        case BinaryOp::EQ: kind = VecPredicate::Kind::EQ; break;
        case BinaryOp::NEQ: kind = VecPredicate::Kind::NEQ; break;
        case BinaryOp::LT: kind = VecPredicate::Kind::LT; break;
        case BinaryOp::LTE: kind = VecPredicate::Kind::LTE; break;
        case BinaryOp::GT: kind = VecPredicate::Kind::GT; break;
        case BinaryOp::GTE: kind = VecPredicate::Kind::GTE; break;
        default: return false;
        }
        if (!bin->left || !bin->right) return false;

        Value lit_val;
        const ColumnRefExpr* cr = std::get_if<ColumnRefExpr>(&bin->left->node);
        bool flipped = false;
        if (cr != nullptr && is_lit_or_param(*bin->right, params, lit_val)) {
            flipped = false;
        } else {
            cr = std::get_if<ColumnRefExpr>(&bin->right->node);
            if (cr != nullptr && is_lit_or_param(*bin->left, params, lit_val)) {
                flipped = true;
            } else {
                return false;
            }
        }
        auto ci = table.resolve_column(cr->table_name, cr->column_name);
        if (!ci) return false;
        const DataType ctype = table.columns[*ci].type;
        if (!is_vectorizable_type(ctype)) return false;

        // Ensure literal type is cleanly compatible with column type (avoid mixed edge cases).
        if (!is_null(lit_val)) {
            const DataType lt = value_type(lit_val);
            if (ctype == DataType::INT64 && lt != DataType::INT64) return false;
            if (ctype == DataType::DOUBLE && lt != DataType::DOUBLE && lt != DataType::INT64) {
                return false;
            }
            if (ctype == DataType::DOUBLE && lt == DataType::INT64) {
                lit_val = static_cast<double>(std::get<int64_t>(lit_val));
            }
            if (ctype == DataType::VARCHAR && lt != DataType::VARCHAR) return false;
        }

        VecPredicate pred{};
        pred.col_idx = *ci;
        pred.col_type = ctype;
        pred.kind = flipped ? flip_op(kind) : kind;
        pred.lit_is_null = is_null(lit_val);
        pred.literal = std::move(lit_val);
        out.push_back(std::move(pred));
        return true;
    }
    if (const auto* un = std::get_if<UnaryExpr>(&expr.node)) {
        if ((un->op == UnaryOp::IS_NULL || un->op == UnaryOp::IS_NOT_NULL) && un->operand) {
            const auto* cr = std::get_if<ColumnRefExpr>(&un->operand->node);
            if (!cr) return false;
            auto ci = table.resolve_column(cr->table_name, cr->column_name);
            if (!ci) return false;
            if (!is_vectorizable_type(table.columns[*ci].type)) return false;
            VecPredicate pred{};
            pred.col_idx = *ci;
            pred.col_type = table.columns[*ci].type;
            pred.kind = (un->op == UnaryOp::IS_NULL) ? VecPredicate::Kind::IS_NULL
                                                     : VecPredicate::Kind::IS_NOT_NULL;
            out.push_back(std::move(pred));
            return true;
        }
    }
    return false;
}

template <typename T>
inline bool cmp_op(T a, T b, VecPredicate::Kind k) noexcept
{
    switch (k) {
    case VecPredicate::Kind::EQ: return a == b;
    case VecPredicate::Kind::NEQ: return a != b;
    case VecPredicate::Kind::LT: return a < b;
    case VecPredicate::Kind::LTE: return a <= b;
    case VecPredicate::Kind::GT: return a > b;
    case VecPredicate::Kind::GTE: return a >= b;
    default: return false;
    }
}

void apply_filter(ColumnBatch& batch, const VecPredicate& pred) noexcept
{
    const ColumnVector& col = batch.columns[pred.batch_col];
    const uint8_t* valid = col.validity.data();
    const bool identity = batch.sel.is_identity;
    const uint16_t in_count = identity ? static_cast<uint16_t>(batch.row_count) : batch.sel.count;
    uint16_t out_count = 0;

    if (pred.kind == VecPredicate::Kind::IS_NULL) {
        for (uint16_t i = 0; i < in_count; ++i) {
            const uint16_t row = identity ? i : batch.sel.indices[i];
            if (valid[row] == 0) {
                batch.sel.indices[out_count++] = row;
            }
        }
    } else if (pred.kind == VecPredicate::Kind::IS_NOT_NULL) {
        for (uint16_t i = 0; i < in_count; ++i) {
            const uint16_t row = identity ? i : batch.sel.indices[i];
            if (valid[row] != 0) {
                batch.sel.indices[out_count++] = row;
            }
        }
    } else if (pred.lit_is_null) {
        // SQL 3VL: any comparison with NULL evaluates to UNKNOWN (false in WHERE).
        out_count = 0;
    } else if (pred.col_type == DataType::INT64) {
        const int64_t rhs = std::get<int64_t>(pred.literal);
        const int64_t* data = col.int_data.data();
        for (uint16_t i = 0; i < in_count; ++i) {
            const uint16_t row = identity ? i : batch.sel.indices[i];
            if (valid[row] != 0 && cmp_op(data[row], rhs, pred.kind)) {
                batch.sel.indices[out_count++] = row;
            }
        }
    } else if (pred.col_type == DataType::DOUBLE) {
        const double rhs = std::get<double>(pred.literal);
        const double* data = col.dbl_data.data();
        for (uint16_t i = 0; i < in_count; ++i) {
            const uint16_t row = identity ? i : batch.sel.indices[i];
            if (valid[row] != 0 && cmp_op(data[row], rhs, pred.kind)) {
                batch.sel.indices[out_count++] = row;
            }
        }
    } else if (pred.col_type == DataType::VARCHAR) {
        const std::string_view rhs = std::get<std::string>(pred.literal);
        const std::string_view* data = col.str_views.data();
        for (uint16_t i = 0; i < in_count; ++i) {
            const uint16_t row = identity ? i : batch.sel.indices[i];
            if (valid[row] != 0 && cmp_op(data[row], rhs, pred.kind)) {
                batch.sel.indices[out_count++] = row;
            }
        }
    }

    batch.sel.count = out_count;
    batch.sel.is_identity = false;
}

struct AggSpec {
    enum class Kind : uint8_t { COUNT_STAR, COUNT_COL, SUM, AVG, MIN, MAX };
    Kind kind{Kind::COUNT_STAR};
    std::size_t col_idx{0};
    std::size_t batch_col{0};
    DataType col_type{DataType::INT64};
    std::string output_name;
};

struct AggState {
    int64_t count{0};
    int64_t sum_int{0};
    double sum_dbl{0.0};
    int64_t minmax_int{0};
    double minmax_dbl{0.0};
    std::string minmax_str;
    bool has_value{false};
};

// Re-points string_view offsets inside a batch after string_arena reallocation.
inline std::string_view copy_to_arena(std::vector<std::byte>& arena,
                                      std::vector<std::pair<std::size_t, std::size_t>>& pending_fix,
                                      const std::byte* src, std::size_t len)
{
    const std::size_t off = arena.size();
    if (len > 0) {
        arena.resize(off + len);
        std::memcpy(arena.data() + off, src, len);
    }
    pending_fix.emplace_back(off, len);
    return std::string_view(reinterpret_cast<const char*>(src), len);
}

// Decodes ONLY required columns (projection pushdown!) directly from raw inline tuple bytes.
bool decode_tuple_projected_into_batch(std::span<const std::byte> payload,
                                       const std::vector<int32_t>& col_to_batch,
                                       const std::vector<DataType>& batch_types,
                                       ColumnBatch& batch,
                                       std::vector<std::vector<std::pair<std::size_t, std::size_t>>>& str_fixups)
{
    if (payload.size() < 2) return false;
    const uint16_t num_cols = rd_u16(payload.data());
    std::size_t off = 2;
    const std::size_t len = payload.size();

    for (uint16_t c = 0; c < num_cols; ++c) {
        if (off >= len) return false;
        const auto tag = static_cast<DataType>(static_cast<uint8_t>(payload[off++]));
        const int32_t bcol = (c < col_to_batch.size()) ? col_to_batch[c] : -1;

        switch (tag) {
        case DataType::NULL_TYPE:
            if (bcol >= 0) {
                auto& cv = batch.columns[static_cast<std::size_t>(bcol)];
                cv.validity.push_back(0);
                if (is_int_like_type(cv.type)) cv.int_data.push_back(0);
                else if (cv.type == DataType::DOUBLE) cv.dbl_data.push_back(0.0);
                else if (is_str_like_type(cv.type)) cv.str_views.emplace_back();
            }
            break;
        case DataType::INT64:
        case DataType::TIMESTAMP: {
            if (off + 8 > len) return false;
            if (bcol >= 0) {
                const auto v = static_cast<int64_t>(rd_u64(payload.data() + off));
                auto& cv = batch.columns[static_cast<std::size_t>(bcol)];
                if (cv.type != tag) return false;
                cv.validity.push_back(1);
                cv.int_data.push_back(v);
            }
            off += 8;
            break;
        }
        case DataType::DOUBLE: {
            if (off + 8 > len) return false;
            if (bcol >= 0) {
                const double v = std::bit_cast<double>(rd_u64(payload.data() + off));
                auto& cv = batch.columns[static_cast<std::size_t>(bcol)];
                if (cv.type != DataType::DOUBLE) return false;
                cv.validity.push_back(1);
                cv.dbl_data.push_back(v);
            }
            off += 8;
            break;
        }
        case DataType::DATE: {
            if (off + 4 > len) return false;
            if (bcol >= 0) {
                const auto v = static_cast<int64_t>(static_cast<int32_t>(rd_u32(payload.data() + off)));
                auto& cv = batch.columns[static_cast<std::size_t>(bcol)];
                if (cv.type != DataType::DATE) return false;
                cv.validity.push_back(1);
                cv.int_data.push_back(v);
            }
            off += 4;
            break;
        }
        case DataType::BOOL: {
            if (off + 1 > len) return false;
            if (bcol >= 0) {
                const int64_t v = (static_cast<uint8_t>(payload[off]) != 0U) ? 1 : 0;
                auto& cv = batch.columns[static_cast<std::size_t>(bcol)];
                if (cv.type != DataType::BOOL) return false;
                cv.validity.push_back(1);
                cv.int_data.push_back(v);
            }
            off += 1;
            break;
        }
        case DataType::VARCHAR:
        case DataType::JSON:
    case DataType::NUMERIC:
    case DataType::UUID:
        case DataType::BLOB: {
            if (off + 4 > len) return false;
            const uint32_t slen = rd_u32(payload.data() + off);
            off += 4;
            if (off + slen > len) return false;
            if (bcol >= 0) {
                const auto bi = static_cast<std::size_t>(bcol);
                auto& cv = batch.columns[bi];
                if (cv.type != tag) return false;
                cv.validity.push_back(1);
                cv.str_views.push_back(
                    copy_to_arena(batch.string_arena, str_fixups[bi], payload.data() + off, slen));
            }
            off += slen;
            break;
        }
        default:
            return false;
        }
    }

    // Pad missing trailing columns (e.g. after ALTER TABLE ADD COLUMN) with NULL.
    for (std::size_t bi = 0; bi < batch_types.size(); ++bi) {
        auto& cv = batch.columns[bi];
        if (cv.validity.size() <= batch.row_count) {
            cv.validity.push_back(0);
            if (is_int_like_type(cv.type)) cv.int_data.push_back(0);
            else if (cv.type == DataType::DOUBLE) cv.dbl_data.push_back(0.0);
            else if (is_str_like_type(cv.type)) cv.str_views.emplace_back();
        }
    }
    ++batch.row_count;
    return true;
}

void finalize_batch_string_views(
    ColumnBatch& batch,
    const std::vector<std::vector<std::pair<std::size_t, std::size_t>>>& str_fixups) noexcept
{
    const char* base = reinterpret_cast<const char*>(batch.string_arena.data());
    for (std::size_t bi = 0; bi < batch.columns.size(); ++bi) {
        auto& cv = batch.columns[bi];
        if (!is_str_like_type(cv.type)) continue;
        const auto& fx = str_fixups[bi];
        for (std::size_t r = 0; r < fx.size() && r < cv.str_views.size(); ++r) {
            if (cv.validity[r] != 0) {
                cv.str_views[r] = std::string_view(base + fx[r].first, fx[r].second);
            }
        }
    }
}

Result<void> update_agg_state(AggState& st, const AggSpec& spec, const ColumnVector& cv,
                              uint16_t row)
{
    switch (spec.kind) {
    case AggSpec::Kind::COUNT_STAR:
        ++st.count;
        return {};
    case AggSpec::Kind::COUNT_COL:
        if (cv.validity[row] != 0) ++st.count;
        return {};
    case AggSpec::Kind::SUM:
        if (cv.validity[row] == 0) return {};
        if (spec.col_type == DataType::INT64) {
            const int64_t v = cv.int_data[row];
            int64_t next = 0;
            if (__builtin_add_overflow(st.sum_int, v, &next)) {
                return make_error(ErrorCode::InvalidArgument, "Integer overflow in SUM()");
            }
            st.sum_int = next;
            st.has_value = true;
        } else if (spec.col_type == DataType::DOUBLE) {
            st.sum_dbl += cv.dbl_data[row];
            st.has_value = true;
        }
        return {};
    case AggSpec::Kind::AVG:
        if (cv.validity[row] == 0) return {};
        if (spec.col_type == DataType::INT64) {
            st.sum_dbl += static_cast<double>(cv.int_data[row]);
            ++st.count;
            st.has_value = true;
        } else if (spec.col_type == DataType::DOUBLE) {
            st.sum_dbl += cv.dbl_data[row];
            ++st.count;
            st.has_value = true;
        }
        return {};
    case AggSpec::Kind::MIN:
        if (cv.validity[row] == 0) return {};
        if (spec.col_type == DataType::INT64) {
            const int64_t v = cv.int_data[row];
            if (!st.has_value || v < st.minmax_int) {
                st.minmax_int = v;
                st.has_value = true;
            }
        } else if (spec.col_type == DataType::DOUBLE) {
            const double v = cv.dbl_data[row];
            if (!st.has_value || v < st.minmax_dbl) {
                st.minmax_dbl = v;
                st.has_value = true;
            }
        } else if (spec.col_type == DataType::VARCHAR) {
            const std::string_view v = cv.str_views[row];
            if (!st.has_value || v < st.minmax_str) {
                st.minmax_str.assign(v);
                st.has_value = true;
            }
        }
        return {};
    case AggSpec::Kind::MAX:
        if (cv.validity[row] == 0) return {};
        if (spec.col_type == DataType::INT64) {
            const int64_t v = cv.int_data[row];
            if (!st.has_value || v > st.minmax_int) {
                st.minmax_int = v;
                st.has_value = true;
            }
        } else if (spec.col_type == DataType::DOUBLE) {
            const double v = cv.dbl_data[row];
            if (!st.has_value || v > st.minmax_dbl) {
                st.minmax_dbl = v;
                st.has_value = true;
            }
        } else if (spec.col_type == DataType::VARCHAR) {
            const std::string_view v = cv.str_views[row];
            if (!st.has_value || v > st.minmax_str) {
                st.minmax_str.assign(v);
                st.has_value = true;
            }
        }
        return {};
    }
    return {};
}

Value finalize_agg_value(const AggState& st, const AggSpec& spec)
{
    switch (spec.kind) {
    case AggSpec::Kind::COUNT_STAR:
    case AggSpec::Kind::COUNT_COL:
        return Value{st.count};
    case AggSpec::Kind::SUM:
        if (!st.has_value) return Value{std::monostate{}};
        return (spec.col_type == DataType::DOUBLE) ? Value{st.sum_dbl} : Value{st.sum_int};
    case AggSpec::Kind::AVG:
        if (!st.has_value || st.count == 0) return Value{std::monostate{}};
        return Value{st.sum_dbl / static_cast<double>(st.count)};
    case AggSpec::Kind::MIN:
    case AggSpec::Kind::MAX:
        if (!st.has_value) return Value{std::monostate{}};
        if (spec.col_type == DataType::INT64) return Value{st.minmax_int};
        if (spec.col_type == DataType::DOUBLE) return Value{st.minmax_dbl};
        return Value{st.minmax_str};
    }
    return Value{std::monostate{}};
}

} // namespace

std::optional<Result<QueryResult>> try_execute_vectorized(
    const SelectStmt& stmt, ExecutionContext ctx, std::shared_ptr<const TableInfo> table,
    const std::vector<Value>* params)
{
    // Eligibility gate: single base table, no joins/CTEs/DISTINCT/HAVING/ORDER BY/set ops/subqueries.
    if (table == nullptr || !stmt.ctes.empty() || !stmt.set_ops.empty() || stmt.distinct ||
        stmt.from_table.has_value() || !stmt.joins.empty() || stmt.having_clause != nullptr ||
        !stmt.order_by.empty() || stmt.offset.has_value()) {
        return std::nullopt;
    }
    if (stmt.group_by.size() > 1) {
        return std::nullopt;
    }
    if (ctx.txn != nullptr && ctx.txn->isolation_level == transaction::IsolationLevel::SERIALIZABLE) {
        return std::nullopt; // Keep SSI predicate/tuple tracking on Volcano path.
    }

    // Parse conjunctive WHERE predicates.
    std::vector<VecPredicate> predicates;
    if (stmt.where_clause != nullptr) {
        if (!extract_conjunctive_predicates(*stmt.where_clause, *table, params, predicates)) {
            return std::nullopt;
        }
    }

    // Optional single-column GROUP BY (INT64 or VARCHAR).
    std::optional<std::size_t> group_col_idx;
    DataType group_col_type = DataType::INT64;
    std::string group_col_name;
    if (!stmt.group_by.empty()) {
        const auto* cr = std::get_if<ColumnRefExpr>(&stmt.group_by[0]->node);
        if (cr == nullptr) return std::nullopt;
        auto ci = table->resolve_column(cr->table_name, cr->column_name);
        if (!ci) return std::nullopt;
        const DataType gt = table->columns[*ci].type;
        if (gt != DataType::INT64 && gt != DataType::VARCHAR) return std::nullopt;
        group_col_idx = *ci;
        group_col_type = gt;
        group_col_name = table->columns[*ci].name;
    }

    // Classify SELECT list: either pure projection OR aggregates (+ optional group key).
    struct OutputCol {
        bool is_group_key{false};
        bool is_agg{false};
        std::size_t col_idx{0};
        std::size_t agg_idx{0};
        std::string name;
    };
    std::vector<OutputCol> outputs;
    std::vector<AggSpec> aggs;
    bool has_agg = group_col_idx.has_value();

    for (const auto& item : stmt.select_list) {
        if (item.is_star) {
            if (has_agg || !aggs.empty()) return std::nullopt;
            for (std::size_t i = 0; i < table->columns.size(); ++i) {
                if (!is_vectorizable_type(table->columns[i].type)) return std::nullopt;
                outputs.push_back(OutputCol{false, false, i, 0, table->columns[i].name});
            }
            continue;
        }
        if (item.expr == nullptr) return std::nullopt;
        if (std::holds_alternative<SubqueryExpr>(item.expr->node) ||
            std::holds_alternative<InSubqueryExpr>(item.expr->node) ||
            std::holds_alternative<ExistsExpr>(item.expr->node)) {
            return std::nullopt;
        }
        if (const auto* fn = std::get_if<FunctionCallExpr>(&item.expr->node)) {
            if (fn->distinct || fn->window_spec.has_value()) return std::nullopt;
            has_agg = true;
            AggSpec spec{};
            spec.output_name = item.alias.has_value() ? *item.alias : fn->name;
            if (fn->name == "count" && (fn->is_star || fn->args.empty())) {
                spec.kind = AggSpec::Kind::COUNT_STAR;
                if (!item.alias.has_value()) spec.output_name = "count(*)";
            } else if (fn->args.size() == 1 && fn->args[0] != nullptr) {
                const auto* cr = std::get_if<ColumnRefExpr>(&fn->args[0]->node);
                if (cr == nullptr) return std::nullopt;
                auto ci = table->resolve_column(cr->table_name, cr->column_name);
                if (!ci) return std::nullopt;
                const DataType ct = table->columns[*ci].type;
                if (!is_vectorizable_type(ct)) return std::nullopt;
                spec.col_idx = *ci;
                spec.col_type = ct;
                if (fn->name == "count") spec.kind = AggSpec::Kind::COUNT_COL;
                else if (fn->name == "sum") {
                    if (ct != DataType::INT64 && ct != DataType::DOUBLE) return std::nullopt;
                    spec.kind = AggSpec::Kind::SUM;
                } else if (fn->name == "avg") {
                    if (ct != DataType::INT64 && ct != DataType::DOUBLE) return std::nullopt;
                    spec.kind = AggSpec::Kind::AVG;
                } else if (fn->name == "min") spec.kind = AggSpec::Kind::MIN;
                else if (fn->name == "max") spec.kind = AggSpec::Kind::MAX;
                else return std::nullopt;
                if (!item.alias.has_value()) {
                    spec.output_name = fn->name + "(" + table->columns[*ci].name + ")";
                }
            } else {
                return std::nullopt;
            }
            const std::size_t aidx = aggs.size();
            aggs.push_back(spec);
            outputs.push_back(OutputCol{false, true, 0, aidx, spec.output_name});
        } else if (const auto* cr = std::get_if<ColumnRefExpr>(&item.expr->node)) {
            auto ci = table->resolve_column(cr->table_name, cr->column_name);
            if (!ci) return std::nullopt;
            if (!is_vectorizable_type(table->columns[*ci].type)) return std::nullopt;
            const std::string out_name =
                item.alias.has_value() ? *item.alias : table->columns[*ci].name;
            if (group_col_idx.has_value() && *ci == *group_col_idx) {
                outputs.push_back(OutputCol{true, false, *ci, 0, out_name});
            } else {
                outputs.push_back(OutputCol{false, false, *ci, 0, out_name});
            }
        } else {
            return std::nullopt;
        }
    }

    // Cannot mix non-grouped columns with aggregates.
    if (has_agg) {
        for (const auto& o : outputs) {
            if (!o.is_agg && !o.is_group_key) return std::nullopt;
        }
    }
    if (outputs.empty()) return std::nullopt;

    // Build projection pushdown map (only decode columns referenced by predicates, groups, aggs, or outputs).
    std::vector<int32_t> col_to_batch(table->columns.size(), -1);
    std::vector<DataType> batch_types;
    auto require_col = [&](std::size_t cidx) -> std::size_t {
        if (col_to_batch[cidx] < 0) {
            col_to_batch[cidx] = static_cast<int32_t>(batch_types.size());
            batch_types.push_back(table->columns[cidx].type);
        }
        return static_cast<std::size_t>(col_to_batch[cidx]);
    };
    for (auto& p : predicates) p.batch_col = require_col(p.col_idx);
    std::size_t group_batch_col = 0;
    if (group_col_idx.has_value()) group_batch_col = require_col(*group_col_idx);
    for (auto& a : aggs) {
        if (a.kind != AggSpec::Kind::COUNT_STAR) {
            a.batch_col = require_col(a.col_idx);
        }
    }
    std::vector<std::size_t> proj_batch_cols;
    proj_batch_cols.reserve(outputs.size());
    for (const auto& o : outputs) {
        if (!o.is_agg) {
            proj_batch_cols.push_back(require_col(o.col_idx));
        } else {
            proj_batch_cols.push_back(0);
        }
    }

    ColumnBatch batch;
    batch.columns.resize(batch_types.size());
    batch.string_arena.reserve(64 * 1024);
    std::vector<std::vector<std::pair<std::size_t, std::size_t>>> str_fixups(batch_types.size());

    // Aggregate state
    std::vector<AggState> ungrouped_states(aggs.size());
    bool has_any_row = false;

    std::unordered_map<int64_t, std::vector<AggState>> int_groups;
    std::vector<int64_t> int_group_order;
    bool has_null_group = false;
    std::vector<AggState> null_group_states(aggs.size());

    std::unordered_map<std::string, std::vector<AggState>> str_groups;
    std::vector<std::string> str_group_order;

    QueryResult res{};
    res.used_index = false;
    res.columns.reserve(outputs.size());
    for (const auto& o : outputs) res.columns.push_back(o.name);

    const std::optional<uint64_t> row_limit = (!has_agg) ? stmt.limit : std::nullopt;
    PageID cur_pid = (ctx.catalog != nullptr) ? ctx.catalog->get_table_first_heap_page(table->name)
                                              : table->first_heap_page_id;

    auto flush_batch = [&]() -> Result<bool> {
        if (batch.row_count == 0) return true;
        finalize_batch_string_views(batch, str_fixups);
        for (auto& fx : str_fixups) fx.clear();

        for (const auto& pred : predicates) {
            apply_filter(batch, pred);
            if (batch.sel.count == 0) return true;
        }

        const bool identity = batch.sel.is_identity;
        const uint16_t count = identity ? static_cast<uint16_t>(batch.row_count) : batch.sel.count;

        if (!has_agg) {
            for (uint16_t i = 0; i < count; ++i) {
                const uint16_t r = identity ? i : batch.sel.indices[i];
                Tuple out_row;
                out_row.reserve(outputs.size());
                for (std::size_t oi = 0; oi < outputs.size(); ++oi) {
                    const auto& cv = batch.columns[proj_batch_cols[oi]];
                    if (cv.validity[r] == 0) {
                        out_row.emplace_back(std::monostate{});
                    } else if (cv.type == DataType::INT64) {
                        out_row.emplace_back(cv.int_data[r]);
                    } else if (cv.type == DataType::DOUBLE) {
                        out_row.emplace_back(cv.dbl_data[r]);
                    } else {
                        out_row.emplace_back(std::string(cv.str_views[r]));
                    }
                }
                res.rows.push_back(std::move(out_row));
                if (row_limit.has_value() && res.rows.size() >= *row_limit) {
                    return false; // reached LIMIT
                }
            }
            return true;
        }

        // Vectorized aggregation
        if (!group_col_idx.has_value()) {
            if (count > 0) has_any_row = true;
            for (std::size_t ai = 0; ai < aggs.size(); ++ai) {
                const auto& spec = aggs[ai];
                auto& st = ungrouped_states[ai];
                if (spec.kind == AggSpec::Kind::COUNT_STAR) {
                    st.count += count;
                    continue;
                }
                const auto& cv = batch.columns[spec.batch_col];
                for (uint16_t i = 0; i < count; ++i) {
                    const uint16_t r = identity ? i : batch.sel.indices[i];
                    if (auto ur = update_agg_state(st, spec, cv, r); !ur) {
                        return std::unexpected(ur.error());
                    }
                }
            }
        } else if (group_col_type == DataType::INT64) {
            const auto& gcv = batch.columns[group_batch_col];
            for (uint16_t i = 0; i < count; ++i) {
                const uint16_t r = identity ? i : batch.sel.indices[i];
                std::vector<AggState>* states = nullptr;
                if (gcv.validity[r] == 0) {
                    has_null_group = true;
                    states = &null_group_states;
                } else {
                    const int64_t key = gcv.int_data[r];
                    auto it = int_groups.find(key);
                    if (it == int_groups.end()) {
                        it = int_groups.emplace(key, std::vector<AggState>(aggs.size())).first;
                        int_group_order.push_back(key);
                    }
                    states = &it->second;
                }
                for (std::size_t ai = 0; ai < aggs.size(); ++ai) {
                    const auto& spec = aggs[ai];
                    if (spec.kind == AggSpec::Kind::COUNT_STAR) {
                        ++(*states)[ai].count;
                    } else if (auto ur = update_agg_state((*states)[ai], spec,
                                                          batch.columns[spec.batch_col], r);
                               !ur) {
                        return std::unexpected(ur.error());
                    }
                }
            }
        } else {
            const auto& gcv = batch.columns[group_batch_col];
            for (uint16_t i = 0; i < count; ++i) {
                const uint16_t r = identity ? i : batch.sel.indices[i];
                std::vector<AggState>* states = nullptr;
                if (gcv.validity[r] == 0) {
                    has_null_group = true;
                    states = &null_group_states;
                } else {
                    std::string key(gcv.str_views[r]);
                    auto it = str_groups.find(key);
                    if (it == str_groups.end()) {
                        str_group_order.push_back(key);
                        it = str_groups.emplace(std::move(key), std::vector<AggState>(aggs.size()))
                                 .first;
                    }
                    states = &it->second;
                }
                for (std::size_t ai = 0; ai < aggs.size(); ++ai) {
                    const auto& spec = aggs[ai];
                    if (spec.kind == AggSpec::Kind::COUNT_STAR) {
                        ++(*states)[ai].count;
                    } else if (auto ur = update_agg_state((*states)[ai], spec,
                                                          batch.columns[spec.batch_col], r);
                               !ur) {
                        return std::unexpected(ur.error());
                    }
                }
            }
        }
        return true;
    };

    auto reset_batch = [&]() {
        batch.clear();
        for (std::size_t bi = 0; bi < batch_types.size(); ++bi) {
            batch.columns[bi].reset(batch_types[bi], VECTOR_BATCH_SIZE);
            str_fixups[bi].clear();
        }
    };
    reset_batch();

    while (cur_pid != INVALID_PAGE_ID) {
        auto guard = ctx.buffer_pool->fetch_page_read(cur_pid);
        if (!guard) {
            return Result<QueryResult>(std::unexpected(guard.error()));
        }
        storage::ConstSlottedPage sp(guard->data());
        const uint16_t slot_count = sp.slot_count();
        for (SlotID sid = 0; sid < slot_count; ++sid) {
            if (sp.is_slot_deleted(sid) || sp.is_slot_forwarded(sid)) continue;
            auto raw = sp.get_tuple(sid);
            if (!raw) return Result<QueryResult>(std::unexpected(raw.error()));
            const auto hdr = transaction::MvccManager::decode_header(*raw);
            if (ctx.txn_manager != nullptr &&
                !ctx.txn_manager->mvcc_manager().is_visible(hdr, ctx.snapshot)) {
                continue;
            }
            if ((hdr.flags & transaction::MvccHeader::FLAG_OVERFLOW) != 0U) {
                return std::nullopt; // Overflow tuple: fall back transparently to Volcano.
            }
            const auto payload = transaction::MvccManager::decode_payload(*raw);
            if (!decode_tuple_projected_into_batch(payload, col_to_batch, batch_types, batch,
                                                   str_fixups)) {
                return std::nullopt; // Unsupported/mismatched physical encoding: fall back cleanly.
            }
            if (batch.row_count >= VECTOR_BATCH_SIZE) {
                auto cont = flush_batch();
                if (!cont) return Result<QueryResult>(std::unexpected(cont.error()));
                if (!*cont) {
                    res.affected_rows = res.rows.size();
                    return Result<QueryResult>(std::move(res));
                }
                reset_batch();
            }
        }
        cur_pid = sp.next_page_id();
    }

    auto cont = flush_batch();
    if (!cont) return Result<QueryResult>(std::unexpected(cont.error()));

    if (has_agg) {
        auto emit_group = [&](const Value& gkey, const std::vector<AggState>& states) {
            Tuple row;
            row.reserve(outputs.size());
            for (const auto& o : outputs) {
                if (o.is_group_key) row.push_back(gkey);
                else row.push_back(finalize_agg_value(states[o.agg_idx], aggs[o.agg_idx]));
            }
            res.rows.push_back(std::move(row));
        };
        if (!group_col_idx.has_value()) {
            Tuple row;
            row.reserve(outputs.size());
            for (const auto& o : outputs) {
                row.push_back(finalize_agg_value(ungrouped_states[o.agg_idx], aggs[o.agg_idx]));
            }
            (void)has_any_row;
            res.rows.push_back(std::move(row));
        } else if (group_col_type == DataType::INT64) {
            if (has_null_group) emit_group(Value{std::monostate{}}, null_group_states);
            for (int64_t k : int_group_order) {
                emit_group(Value{k}, int_groups[k]);
            }
        } else {
            if (has_null_group) emit_group(Value{std::monostate{}}, null_group_states);
            for (const auto& k : str_group_order) {
                emit_group(Value{k}, str_groups[k]);
            }
        }
        if (stmt.limit.has_value() && res.rows.size() > *stmt.limit) {
            res.rows.resize(*stmt.limit);
        }
    }

    res.affected_rows = res.rows.size();
    return Result<QueryResult>(std::move(res));
}

} // namespace tinydb::query
