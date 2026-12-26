#include "tinydb/query/optimizer.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>
#include <unordered_set>

#include "tinydb/query/executor.hpp"

namespace tinydb::query {

namespace {

void collect_conjuncts(const Expr* expr, std::vector<const Expr*>& out)
{
    if (expr == nullptr) {
        return;
    }
    if (const auto* bin = std::get_if<BinaryExpr>(&expr->node);
        bin != nullptr && bin->op == BinaryOp::AND) {
        collect_conjuncts(bin->left.get(), out);
        collect_conjuncts(bin->right.get(), out);
        return;
    }
    out.push_back(expr);
}

BinaryOp flip_cmp(BinaryOp op) noexcept
{
    switch (op) {
    case BinaryOp::LT: return BinaryOp::GT;
    case BinaryOp::LTE: return BinaryOp::GTE;
    case BinaryOp::GT: return BinaryOp::LT;
    case BinaryOp::GTE: return BinaryOp::LTE;
    default: return op;
    }
}

double clamp_sel(double s) noexcept
{
    if (std::isnan(s)) return 0.5;
    return std::clamp(s, 1e-6, 1.0);
}

bool expr_is_column_in_schema(const Expr& expr, const TableInfo& schema)
{
    if (const auto* cr = std::get_if<ColumnRefExpr>(&expr.node)) {
        return schema.resolve_column(cr->table_name, cr->column_name).has_value();
    }
    return false;
}

bool expr_only_uses_column(const Expr* expr, const TableInfo& table, std::size_t target_col_idx)
{
    if (expr == nullptr) {
        return true;
    }
    return std::visit(
        [&](const auto& node) -> bool {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, LiteralExpr> || std::is_same_v<N, ParamExpr>) {
                return true;
            } else if constexpr (std::is_same_v<N, ColumnRefExpr>) {
                auto idx = table.find_column(node.column_name);
                return idx.has_value() && *idx == target_col_idx;
            } else if constexpr (std::is_same_v<N, UnaryExpr>) {
                return expr_only_uses_column(node.operand.get(), table, target_col_idx);
            } else if constexpr (std::is_same_v<N, BinaryExpr>) {
                return expr_only_uses_column(node.left.get(), table, target_col_idx) &&
                       expr_only_uses_column(node.right.get(), table, target_col_idx);
            } else if constexpr (std::is_same_v<N, FunctionCallExpr>) {
                if (node.is_star) {
                    return false;
                }
                for (const auto& a : node.args) {
                    if (!expr_only_uses_column(a.get(), table, target_col_idx)) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<N, CastExpr>) {
                return expr_only_uses_column(node.expr.get(), table, target_col_idx);
            } else if constexpr (std::is_same_v<N, CaseExpr>) {
                if (!expr_only_uses_column(node.operand.get(), table, target_col_idx)) {
                    return false;
                }
                for (const auto& br : node.branches) {
                    if (!expr_only_uses_column(br.when_expr.get(), table, target_col_idx) ||
                        !expr_only_uses_column(br.then_expr.get(), table, target_col_idx)) {
                        return false;
                    }
                }
                return expr_only_uses_column(node.else_expr.get(), table, target_col_idx);
            } else if constexpr (std::is_same_v<N, InListExpr>) {
                if (!expr_only_uses_column(node.expr.get(), table, target_col_idx)) {
                    return false;
                }
                for (const auto& it : node.list) {
                    if (!expr_only_uses_column(it.get(), table, target_col_idx)) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<N, BetweenExpr>) {
                return expr_only_uses_column(node.expr.get(), table, target_col_idx) &&
                       expr_only_uses_column(node.low.get(), table, target_col_idx) &&
                       expr_only_uses_column(node.high.get(), table, target_col_idx);
            } else {
                // Subqueries may reference arbitrary columns/tables.
                return false;
            }
        },
        expr->node);
}

bool where_excludes_nulls_for_column(const Expr* where_clause, const TableInfo& table,
                                     std::size_t col_idx)
{
    if (where_clause == nullptr) {
        return false;
    }
    std::vector<const Expr*> conjuncts;
    collect_conjuncts(where_clause, conjuncts);
    for (const Expr* conj : conjuncts) {
        if (const auto* u = std::get_if<UnaryExpr>(&conj->node);
            u != nullptr && u->op == UnaryOp::IS_NOT_NULL && u->operand != nullptr) {
            if (const auto* cr = std::get_if<ColumnRefExpr>(&u->operand->node)) {
                auto idx = table.find_column(cr->column_name);
                if (idx.has_value() && *idx == col_idx) {
                    return true;
                }
            }
        }
        if (const auto* b = std::get_if<BinaryExpr>(&conj->node); b != nullptr) {
            if (b->op == BinaryOp::EQ || b->op == BinaryOp::LT || b->op == BinaryOp::LTE ||
                b->op == BinaryOp::GT || b->op == BinaryOp::GTE) {
                if (const auto* cr = std::get_if<ColumnRefExpr>(&b->left->node)) {
                    auto idx = table.find_column(cr->column_name);
                    if (idx.has_value() && *idx == col_idx) return true;
                }
                if (const auto* cr = std::get_if<ColumnRefExpr>(&b->right->node)) {
                    auto idx = table.find_column(cr->column_name);
                    if (idx.has_value() && *idx == col_idx) return true;
                }
            }
        }
    }
    return false;
}

bool has_non_wildcard_prefix(std::string_view pattern) noexcept
{
    return !pattern.empty() && pattern[0] != '%' && pattern[0] != '_';
}

std::optional<Value> try_eval_const(const Expr* expr, const std::vector<Value>* params)
{
    if (expr == nullptr) {
        return std::nullopt;
    }
    if (const auto* lit = std::get_if<LiteralExpr>(&expr->node)) {
        return lit->value;
    }
    if (const auto* p = std::get_if<ParamExpr>(&expr->node)) {
        if (params != nullptr && p->index < params->size()) {
            return (*params)[p->index];
        }
        return std::nullopt;
    }
    auto res = evaluate_expr(*expr, nullptr, nullptr, params);
    if (!res) {
        return std::nullopt;
    }
    return std::move(*res);
}

std::optional<double> estimate_range_from_bounds(const ColumnStats& cs, BinaryOp op,
                                                 const Value& lit) noexcept
{
    const auto& bounds = cs.histogram_bounds;
    if (bounds.size() < 2) {
        return std::nullopt;
    }
    auto it = std::lower_bound(bounds.begin(), bounds.end(), lit,
                               [](const Value& a, const Value& b) {
                                   return compare_keys(a, b) < 0;
                               });
    const double bcount = static_cast<double>(bounds.size());
    const double k = static_cast<double>(std::distance(bounds.begin(), it));
    const double frac = std::clamp((k + 0.5) / bcount, 1e-4, 1.0 - 1e-4);
    if (op == BinaryOp::LT || op == BinaryOp::LTE) {
        return frac;
    }
    if (op == BinaryOp::GT || op == BinaryOp::GTE) {
        return 1.0 - frac;
    }
    return std::nullopt;
}

} // namespace

std::optional<IndexRangeBounds> extract_index_bounds_for_index(
    const TableInfo* table, const IndexInfo& idx, const Expr* where_clause,
    const std::vector<Value>* params)
{
    if (table == nullptr || where_clause == nullptr || idx.is_composite()) {
        return std::nullopt;
    }
    std::vector<const Expr*> conjuncts;
    collect_conjuncts(where_clause, conjuncts);

    std::optional<Value> low;
    std::optional<Value> high;
    bool low_inc = true;
    bool high_inc = true;
    bool matched_eq = false;
    bool matched_any = false;

    for (const Expr* conj : conjuncts) {
        if (const auto* bw = std::get_if<BetweenExpr>(&conj->node);
            bw != nullptr && !bw->negated && bw->expr != nullptr && bw->low != nullptr &&
            bw->high != nullptr) {
            const auto* cr = std::get_if<ColumnRefExpr>(&bw->expr->node);
            if (cr == nullptr) continue;
            auto col_idx = table->find_column(cr->column_name);
            if (!col_idx || *col_idx != idx.column_index) continue;
            auto lv = try_eval_const(bw->low.get(), params);
            auto hv = try_eval_const(bw->high.get(), params);
            if (lv && !is_null(*lv) && hv && !is_null(*hv)) {
                auto lc = coerce_value(*lv, idx.key_type);
                auto hc = coerce_value(*hv, idx.key_type);
                if (lc && hc) {
                    matched_any = true;
                    if (!low || compare_keys(*lc, *low) > 0) {
                        low = *lc;
                        low_inc = true;
                    }
                    if (!high || compare_keys(*hc, *high) < 0) {
                        high = *hc;
                        high_inc = true;
                    }
                }
            }
            continue;
        }

        const auto* bin = std::get_if<BinaryExpr>(&conj->node);
        if (bin == nullptr) {
            continue;
        }
        if (bin->op != BinaryOp::EQ && bin->op != BinaryOp::LT && bin->op != BinaryOp::LTE &&
            bin->op != BinaryOp::GT && bin->op != BinaryOp::GTE) {
            continue;
        }

        const ColumnRefExpr* col_ref = nullptr;
        const Expr* val_expr = nullptr;
        BinaryOp effective_op = bin->op;

        if (const auto* lc = std::get_if<ColumnRefExpr>(&bin->left->node)) {
            col_ref = lc;
            val_expr = bin->right.get();
        } else if (const auto* rc = std::get_if<ColumnRefExpr>(&bin->right->node)) {
            col_ref = rc;
            val_expr = bin->left.get();
            effective_op = flip_cmp(bin->op);
        } else {
            continue;
        }

        auto col_idx = table->find_column(col_ref->column_name);
        if (!col_idx || *col_idx != idx.column_index) {
            continue;
        }

        auto val_res = try_eval_const(val_expr, params);
        if (!val_res || is_null(*val_res)) {
            continue;
        }
        auto coerced = coerce_value(*val_res, idx.key_type);
        if (!coerced) {
            continue;
        }

        matched_any = true;
        switch (effective_op) {
        case BinaryOp::EQ:
            low = *coerced;
            high = *coerced;
            low_inc = true;
            high_inc = true;
            matched_eq = true;
            break;
        case BinaryOp::GT:
            if (!low || compare_keys(*coerced, *low) > 0 ||
                (compare_keys(*coerced, *low) == 0 && low_inc)) {
                low = *coerced;
                low_inc = false;
            }
            break;
        case BinaryOp::GTE:
            if (!low || compare_keys(*coerced, *low) > 0) {
                low = *coerced;
                low_inc = true;
            }
            break;
        case BinaryOp::LT:
            if (!high || compare_keys(*coerced, *high) < 0 ||
                (compare_keys(*coerced, *high) == 0 && high_inc)) {
                high = *coerced;
                high_inc = false;
            }
            break;
        case BinaryOp::LTE:
            if (!high || compare_keys(*coerced, *high) < 0) {
                high = *coerced;
                high_inc = true;
            }
            break;
        default:
            break;
        }
    }

    if (!matched_any) {
        return std::nullopt;
    }
    return IndexRangeBounds{idx, std::move(low), std::move(high), low_inc, high_inc, matched_eq};
}

std::optional<IndexRangeBounds> extract_best_index_bounds(const TableInfo* table,
                                                          const Expr* where_clause,
                                                          const std::vector<Value>* params)
{
    if (table == nullptr || where_clause == nullptr || table->indexes.empty()) {
        return std::nullopt;
    }
    std::optional<IndexRangeBounds> best_range;
    for (const auto& idx : table->indexes) {
        auto bounds = extract_index_bounds_for_index(table, idx, where_clause, params);
        if (!bounds.has_value()) {
            continue;
        }
        if (bounds->matched_eq) {
            return bounds;
        }
        if (!best_range.has_value()) {
            best_range = std::move(bounds);
        }
    }
    return best_range;
}

double Optimizer::estimate_table_rows(const TableInfo& table) const noexcept
{
    if (stats_ != nullptr) {
        if (auto ts = stats_->get_table_stats(table.name); ts.has_value()) {
            return static_cast<double>(ts->row_count);
        }
    }
    return CostConstants::DEFAULT_ROW_COUNT;
}

double Optimizer::estimate_table_pages(const TableInfo& table) const noexcept
{
    if (stats_ != nullptr) {
        if (auto ts = stats_->get_table_stats(table.name); ts.has_value()) {
            return std::max(1.0, static_cast<double>(ts->page_count));
        }
    }
    return CostConstants::DEFAULT_PAGE_COUNT;
}

const ColumnStats* Optimizer::find_col_stats(const TableStats* ts,
                                             std::string_view col_name) const noexcept
{
    if (ts == nullptr) {
        return nullptr;
    }
    auto it = ts->columns.find(to_lower_ascii(col_name));
    return (it != ts->columns.end()) ? &it->second : nullptr;
}

double Optimizer::estimate_col_eq_selectivity(const TableStats* ts, std::string_view col_name,
                                              const Value* literal) const noexcept
{
    const ColumnStats* cs = find_col_stats(ts, col_name);
    if (cs == nullptr || cs->ndv == 0) {
        return 0.01;
    }
    if (literal != nullptr && !is_null(*literal) && cs->min_val.has_value() &&
        cs->max_val.has_value()) {
        if (compare_keys(*literal, *cs->min_val) < 0 ||
            compare_keys(*literal, *cs->max_val) > 0) {
            return 1e-4;
        }
    }
    return clamp_sel(1.0 / static_cast<double>(cs->ndv));
}

double Optimizer::estimate_col_range_selectivity(const TableStats* ts, std::string_view col_name,
                                                 BinaryOp op, const Value& literal) const noexcept
{
    const ColumnStats* cs = find_col_stats(ts, col_name);
    if (cs != nullptr) {
        if (auto hist = estimate_range_from_bounds(*cs, op, literal); hist.has_value()) {
            return clamp_sel(*hist);
        }
        if (cs->min_val.has_value() && cs->max_val.has_value()) {
            if ((op == BinaryOp::LT || op == BinaryOp::LTE) &&
                compare_keys(literal, *cs->min_val) < 0) {
                return 1e-4;
            }
            if ((op == BinaryOp::GT || op == BinaryOp::GTE) &&
                compare_keys(literal, *cs->max_val) > 0) {
                return 1e-4;
            }
            if ((op == BinaryOp::LT || op == BinaryOp::LTE) &&
                compare_keys(literal, *cs->max_val) >= 0) {
                return 1.0;
            }
            if ((op == BinaryOp::GT || op == BinaryOp::GTE) &&
                compare_keys(literal, *cs->min_val) <= 0) {
                return 1.0;
            }
        }
    }
    return 0.33;
}

double Optimizer::estimate_selectivity(const TableInfo& table, const Expr* predicate,
                                       const std::vector<Value>* params) const
{
    if (predicate == nullptr) {
        return 1.0;
    }
    const auto ts_opt = (stats_ != nullptr) ? stats_->get_table_stats(table.name) : std::nullopt;
    const TableStats* ts = ts_opt.has_value() ? &*ts_opt : nullptr;

    return std::visit(
        [&](const auto& node) -> double {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, BinaryExpr>) {
                if (node.op == BinaryOp::AND) {
                    return clamp_sel(estimate_selectivity(table, node.left.get(), params) *
                                     estimate_selectivity(table, node.right.get(), params));
                }
                if (node.op == BinaryOp::OR) {
                    const double a = estimate_selectivity(table, node.left.get(), params);
                    const double b = estimate_selectivity(table, node.right.get(), params);
                    return clamp_sel(a + b - a * b);
                }
                if (node.op == BinaryOp::LIKE || node.op == BinaryOp::ILIKE ||
                    node.op == BinaryOp::NOT_LIKE || node.op == BinaryOp::NOT_ILIKE) {
                    double base = 0.25;
                    if (auto pat = try_eval_const(node.right.get(), params);
                        pat.has_value() && std::holds_alternative<std::string>(*pat)) {
                        if (has_non_wildcard_prefix(std::get<std::string>(*pat))) {
                            base = 0.10;
                        }
                    }
                    if (node.op == BinaryOp::NOT_LIKE || node.op == BinaryOp::NOT_ILIKE) {
                        return clamp_sel(1.0 - base);
                    }
                    return clamp_sel(base);
                }

                const ColumnRefExpr* cr = nullptr;
                const Expr* val_expr = nullptr;
                BinaryOp op = node.op;
                if (node.left && std::holds_alternative<ColumnRefExpr>(node.left->node)) {
                    cr = &std::get<ColumnRefExpr>(node.left->node);
                    val_expr = node.right.get();
                } else if (node.right && std::holds_alternative<ColumnRefExpr>(node.right->node)) {
                    cr = &std::get<ColumnRefExpr>(node.right->node);
                    val_expr = node.left.get();
                    op = flip_cmp(node.op);
                }
                if (cr == nullptr) {
                    return 0.5;
                }
                auto val = try_eval_const(val_expr, params);
                if (op == BinaryOp::EQ) {
                    return estimate_col_eq_selectivity(ts, cr->column_name,
                                                       val.has_value() ? &*val : nullptr);
                }
                if (op == BinaryOp::NEQ) {
                    const double eq_s = estimate_col_eq_selectivity(
                        ts, cr->column_name, val.has_value() ? &*val : nullptr);
                    return clamp_sel(1.0 - eq_s);
                }
                if (op == BinaryOp::LT || op == BinaryOp::LTE || op == BinaryOp::GT ||
                    op == BinaryOp::GTE) {
                    if (val.has_value() && !is_null(*val)) {
                        return estimate_col_range_selectivity(ts, cr->column_name, op, *val);
                    }
                    return 0.33;
                }
                return 0.5;
            } else if constexpr (std::is_same_v<N, UnaryExpr>) {
                if (node.op == UnaryOp::NOT) {
                    return clamp_sel(1.0 - estimate_selectivity(table, node.operand.get(), params));
                }
                if (node.op == UnaryOp::IS_NULL || node.op == UnaryOp::IS_NOT_NULL) {
                    double null_s = 0.05;
                    if (node.operand && std::holds_alternative<ColumnRefExpr>(node.operand->node)) {
                        const auto& cr = std::get<ColumnRefExpr>(node.operand->node);
                        const ColumnStats* cs = find_col_stats(ts, cr.column_name);
                        if (cs != nullptr && ts != nullptr && ts->row_count > 0) {
                            null_s = static_cast<double>(cs->null_count) /
                                     static_cast<double>(ts->row_count);
                        }
                    }
                    return clamp_sel(node.op == UnaryOp::IS_NULL ? null_s : (1.0 - null_s));
                }
                return 0.5;
            } else if constexpr (std::is_same_v<N, BetweenExpr>) {
                double base = 0.25;
                if (node.expr && std::holds_alternative<ColumnRefExpr>(node.expr->node)) {
                    const auto& cr = std::get<ColumnRefExpr>(node.expr->node);
                    auto lv = try_eval_const(node.low.get(), params);
                    auto hv = try_eval_const(node.high.get(), params);
                    if (lv && !is_null(*lv) && hv && !is_null(*hv)) {
                        const double hi_s =
                            estimate_col_range_selectivity(ts, cr.column_name, BinaryOp::LTE, *hv);
                        const double lo_s =
                            estimate_col_range_selectivity(ts, cr.column_name, BinaryOp::LT, *lv);
                        base = std::max(1e-4, hi_s - lo_s);
                    }
                }
                return clamp_sel(node.negated ? (1.0 - base) : base);
            } else if constexpr (std::is_same_v<N, InListExpr>) {
                double eq_s = 0.01;
                if (node.expr && std::holds_alternative<ColumnRefExpr>(node.expr->node)) {
                    const auto& cr = std::get<ColumnRefExpr>(node.expr->node);
                    const ColumnStats* cs = find_col_stats(ts, cr.column_name);
                    if (cs != nullptr && cs->ndv > 0) {
                        eq_s = 1.0 / static_cast<double>(cs->ndv);
                    }
                }
                const double base =
                    std::min(1.0, static_cast<double>(std::max<std::size_t>(1, node.list.size())) *
                                      eq_s);
                return clamp_sel(node.negated ? (1.0 - base) : base);
            } else if constexpr (std::is_same_v<N, LiteralExpr>) {
                if (const auto* b = std::get_if<bool>(&node.value)) {
                    return *b ? 1.0 : 1e-6;
                }
                return 0.5;
            } else {
                return 0.5;
            }
        },
        predicate->node);
}

double Optimizer::estimate_join_selectivity(const TableInfo& left_schema, const Expr* left_key,
                                            const TableInfo& right_schema,
                                            const Expr* right_key) const
{
    double left_ndv = CostConstants::DEFAULT_NDV;
    double right_ndv = CostConstants::DEFAULT_NDV;
    if (stats_ != nullptr && left_key != nullptr) {
        if (const auto* cr = std::get_if<ColumnRefExpr>(&left_key->node)) {
            const std::string tname =
                cr->table_name.empty() ? left_schema.name : cr->table_name;
            auto ts = stats_->get_table_stats(tname);
            if (!ts.has_value()) {
                if (auto idx = left_schema.resolve_column(cr->table_name, cr->column_name);
                    idx.has_value() && !left_schema.columns[*idx].table_qualifier.empty()) {
                    ts = stats_->get_table_stats(left_schema.columns[*idx].table_qualifier);
                }
            }
            if (ts.has_value()) {
                if (const auto* cs = find_col_stats(&*ts, cr->column_name);
                    cs != nullptr && cs->ndv > 0) {
                    left_ndv = static_cast<double>(cs->ndv);
                }
            }
        }
    }
    if (stats_ != nullptr && right_key != nullptr) {
        if (const auto* cr = std::get_if<ColumnRefExpr>(&right_key->node)) {
            const std::string tname =
                cr->table_name.empty() ? right_schema.name : cr->table_name;
            auto ts = stats_->get_table_stats(tname);
            if (!ts.has_value()) {
                if (auto idx = right_schema.resolve_column(cr->table_name, cr->column_name);
                    idx.has_value() && !right_schema.columns[*idx].table_qualifier.empty()) {
                    ts = stats_->get_table_stats(right_schema.columns[*idx].table_qualifier);
                }
            }
            if (ts.has_value()) {
                if (const auto* cs = find_col_stats(&*ts, cr->column_name);
                    cs != nullptr && cs->ndv > 0) {
                    right_ndv = static_cast<double>(cs->ndv);
                }
            }
        }
    }
    return clamp_sel(1.0 / std::max({1.0, left_ndv, right_ndv}));
}

ScanPlanChoice Optimizer::choose_scan(const TableInfo& table, const Expr* where_clause,
                                      const std::vector<SelectItem>* select_list,
                                      const std::vector<OrderByItem>* order_by,
                                      std::optional<uint64_t> limit, bool has_group_by,
                                      const std::vector<Value>* params, bool has_distinct) const
{
    const auto ts_opt = (stats_ != nullptr) ? stats_->get_table_stats(table.name) : std::nullopt;
    const TableStats* ts = ts_opt.has_value() ? &*ts_opt : nullptr;
    const double n_rows = ts ? static_cast<double>(ts->row_count) : CostConstants::DEFAULT_ROW_COUNT;
    const double n_pages =
        ts ? std::max(1.0, static_cast<double>(ts->page_count)) : CostConstants::DEFAULT_PAGE_COUNT;

    const double sel_where = estimate_selectivity(table, where_clause, params);
    const double est_rows = (n_rows <= 0.0) ? 0.0 : std::max(1.0, n_rows * sel_where);

    // Base SeqScan cost
    ScanPlanChoice best{};
    best.strategy = ScanStrategy::SEQ_SCAN;
    best.cost.startup_cost = 0.0;
    best.cost.total_cost = n_pages * CostConstants::SEQ_PAGE_COST +
                           n_rows * (CostConstants::CPU_TUPLE_COST +
                                     (where_clause != nullptr ? CostConstants::CPU_OPERATOR_COST : 0.0));
    best.cost.estimated_rows = est_rows;

    // Check if an index covers ALL referenced columns in SELECT, WHERE, ORDER BY (for IndexOnlyScan).
    auto is_covering_index = [&](const IndexInfo& idx) -> bool {
        if (idx.is_composite()) {
            return false;
        }
        if (select_list == nullptr || select_list->empty()) {
            return false;
        }
        for (const auto& si : *select_list) {
            if (si.is_star || si.expr == nullptr) {
                return false;
            }
            if (!expr_only_uses_column(si.expr.get(), table, idx.column_index)) {
                return false;
            }
        }
        if (where_clause != nullptr &&
            !expr_only_uses_column(where_clause, table, idx.column_index)) {
            return false;
        }
        if (order_by != nullptr) {
            for (const auto& ob : *order_by) {
                if (ob.expr != nullptr) {
                    if (!expr_only_uses_column(ob.expr.get(), table, idx.column_index)) {
                        return false;
                    }
                } else {
                    auto cidx = table.find_column(ob.column_name);
                    if (!cidx.has_value() || *cidx != idx.column_index) {
                        return false;
                    }
                }
            }
        }
        return true;
    };

    const double tree_h = std::max(1.0, std::ceil(std::log2(std::max(2.0, n_rows)) / 6.0));

    // Evaluate all single-column indexes that match WHERE predicates.
    for (const auto& idx : table.indexes) {
        if (idx.is_composite() || idx.is_fulltext) {
            continue;
        }
        auto bounds = extract_index_bounds_for_index(&table, idx, where_clause, params);
        if (!bounds.has_value()) {
            continue;
        }

        // Compute range selectivity for this index.
        double s_idx = 1.0;
        if (bounds->matched_eq && bounds->low.has_value()) {
            if (idx.is_unique) {
                s_idx = 1.0 / std::max(1.0, n_rows);
            } else if (ts == nullptr) {
                // Unanalyzed table: favor exact equality index lookups over blind full scan.
                s_idx = 1.0 / std::max(1.0, n_rows);
            } else {
                s_idx = estimate_col_eq_selectivity(ts, idx.column_name, &*bounds->low);
            }
        } else if (bounds->low.has_value() && bounds->high.has_value()) {
            const double hi_s = estimate_col_range_selectivity(
                ts, idx.column_name, bounds->high_inclusive ? BinaryOp::LTE : BinaryOp::LT,
                *bounds->high);
            const double lo_s = estimate_col_range_selectivity(
                ts, idx.column_name, bounds->low_inclusive ? BinaryOp::LT : BinaryOp::LTE,
                *bounds->low);
            s_idx = clamp_sel(std::max(1e-4, hi_s - lo_s));
        } else if (bounds->low.has_value()) {
            s_idx = estimate_col_range_selectivity(
                ts, idx.column_name, bounds->low_inclusive ? BinaryOp::GTE : BinaryOp::GT,
                *bounds->low);
        } else if (bounds->high.has_value()) {
            s_idx = estimate_col_range_selectivity(
                ts, idx.column_name, bounds->high_inclusive ? BinaryOp::LTE : BinaryOp::LT,
                *bounds->high);
        }

        // If the table has no stats yet, also keep equality lookups favored when unique/selective.
        const double r_idx = (n_rows <= 0.0) ? 0.0 : std::max(1.0, n_rows * s_idx);
        const double p_leaf = std::max(1.0, r_idx / 64.0);
        const double h_pages = std::min(n_pages, r_idx);

        // IndexScan cost
        const double idx_cost =
            (tree_h + p_leaf) * CostConstants::SEQ_PAGE_COST +
            h_pages * CostConstants::RANDOM_PAGE_COST +
            r_idx * (CostConstants::CPU_INDEX_TUPLE_COST + CostConstants::CPU_TUPLE_COST);

        // Prefer IndexOnlyScan if eligible.
        const bool covering = is_covering_index(idx);
        const double cand_cost =
            covering ? ((tree_h + p_leaf) * CostConstants::SEQ_PAGE_COST +
                        r_idx * (CostConstants::CPU_INDEX_TUPLE_COST +
                                 0.25 * CostConstants::RANDOM_PAGE_COST))
                     : idx_cost;
        const ScanStrategy cand_strat =
            covering ? ScanStrategy::INDEX_ONLY_SCAN : ScanStrategy::INDEX_SCAN;

        const bool force_unanalyzed_idx = (ts == nullptr);
        bool is_better = false;
        if (force_unanalyzed_idx &&
            (best.strategy == ScanStrategy::SEQ_SCAN ||
             (bounds->matched_eq && !best.low.has_value() && best.high.has_value()) ||
             (bounds->matched_eq && best.low.has_value() && best.high.has_value() &&
              compare_keys(*best.low, *best.high) != 0) ||
             (bounds->matched_eq &&
              static_cast<uint8_t>(cand_strat) > static_cast<uint8_t>(best.strategy)) ||
             cand_cost < best.cost.total_cost)) {
            is_better = true;
        } else if (cand_cost < best.cost.total_cost) {
            is_better = true;
        } else if (std::abs(cand_cost - best.cost.total_cost) < 1e-9 &&
                   static_cast<uint8_t>(cand_strat) > static_cast<uint8_t>(best.strategy)) {
            is_better = true;
        }
        if (is_better) {
            best.strategy = cand_strat;
            best.index = idx;
            best.low = bounds->low;
            best.high = bounds->high;
            best.low_inclusive = bounds->low_inclusive;
            best.high_inclusive = bounds->high_inclusive;
            best.descending = false;
            best.order_by_satisfied = false;
            best.cost.startup_cost = tree_h * CostConstants::SEQ_PAGE_COST;
            best.cost.total_cost = cand_cost;
            best.cost.estimated_rows = est_rows;
        }
    }

    // Check ORDER BY ... LIMIT index-order pushdown (single table, no GROUP BY, no DISTINCT).
    if (!has_group_by && !has_distinct && order_by != nullptr && order_by->size() == 1) {
        const auto& ob = (*order_by)[0];
        std::optional<std::size_t> order_col_idx;
        if (ob.expr != nullptr) {
            if (const auto* cr = std::get_if<ColumnRefExpr>(&ob.expr->node);
                cr != nullptr && (cr->table_name.empty() ||
                                  to_lower_ascii(cr->table_name) == to_lower_ascii(table.name))) {
                order_col_idx = table.find_column(cr->column_name);
            }
        } else {
            order_col_idx = table.find_column(ob.column_name);
        }

        if (order_col_idx.has_value()) {
            const ColumnDef& col_def = table.columns[*order_col_idx];
            // Only push down ORDER BY when NULLs cannot be silently omitted by the B+Tree index.
            const bool nulls_excluded =
                !col_def.nullable ||
                where_excludes_nulls_for_column(where_clause, table, *order_col_idx);

            if (nulls_excluded) {
                for (const auto& idx : table.indexes) {
                    if (idx.is_composite() || idx.is_fulltext ||
                        idx.column_index != *order_col_idx) {
                        continue;
                    }
                    // Either WHERE is empty, or the chosen/available index is this same index.
                    const bool where_ok =
                        (where_clause == nullptr) ||
                        (best.strategy != ScanStrategy::SEQ_SCAN && best.index.has_value() &&
                         best.index->name == idx.name);
                    if (!where_ok) {
                        continue;
                    }

                    const double k = limit.has_value()
                                         ? std::min(std::max(0.0, static_cast<double>(*limit)),
                                                    std::max(1.0, n_rows))
                                         : std::max(1.0, est_rows);
                    const double ordered_leaf = std::max(1.0, std::ceil(k / 64.0));
                    const double ordered_heap = std::min(n_pages, k);
                    const bool covering = is_covering_index(idx);
                    const double ordered_cost =
                        covering ? ((tree_h + ordered_leaf) * CostConstants::SEQ_PAGE_COST +
                                    k * (CostConstants::CPU_INDEX_TUPLE_COST +
                                         0.25 * CostConstants::RANDOM_PAGE_COST))
                                 : ((tree_h + ordered_leaf) * CostConstants::SEQ_PAGE_COST +
                                    ordered_heap * CostConstants::RANDOM_PAGE_COST +
                                    k * CostConstants::CPU_TUPLE_COST);
                    const double sort_overhead =
                        std::max(1.0, est_rows) *
                        std::log2(std::max(2.0, est_rows)) * CostConstants::CPU_OPERATOR_COST;
                    const double current_with_sort = best.cost.total_cost + sort_overhead;

                    if (ordered_cost <= current_with_sort) {
                        std::optional<Value> low;
                        std::optional<Value> high;
                        bool low_inc = true;
                        bool high_inc = true;
                        if (best.strategy != ScanStrategy::SEQ_SCAN && best.index.has_value() &&
                            best.index->name == idx.name) {
                            low = best.low;
                            high = best.high;
                            low_inc = best.low_inclusive;
                            high_inc = best.high_inclusive;
                        }
                        best.strategy =
                            covering ? ScanStrategy::INDEX_ONLY_SCAN : ScanStrategy::INDEX_SCAN;
                        best.index = idx;
                        best.low = std::move(low);
                        best.high = std::move(high);
                        best.low_inclusive = low_inc;
                        best.high_inclusive = high_inc;
                        best.descending = !ob.ascending;
                        best.order_by_satisfied = true;
                        best.cost.startup_cost = tree_h * CostConstants::SEQ_PAGE_COST;
                        best.cost.total_cost = ordered_cost;
                        best.cost.estimated_rows = est_rows;
                        break;
                    }
                }
            }
        }
    }

    return best;
}

JoinPlanChoice Optimizer::choose_join(JoinType join_type, const TableInfo& left_schema,
                                      double left_rows, const TableInfo& right_schema,
                                      double right_rows, const Expr* on_condition) const
{
    JoinPlanChoice choice{};
    const double lrows = std::max(1.0, left_rows);
    const double rrows = std::max(1.0, right_rows);

    const double nl_cost = lrows * rrows * CostConstants::CPU_OPERATOR_COST;
    choice.strategy = JoinStrategy::NESTED_LOOP_JOIN;
    choice.cost.startup_cost = 0.0;
    choice.cost.total_cost = nl_cost;
    choice.cost.estimated_rows =
        (join_type == JoinType::CROSS) ? (lrows * rrows) : std::max(1.0, lrows * rrows * 0.1);

    if (join_type != JoinType::CROSS && on_condition != nullptr) {
        if (const auto* bin = std::get_if<BinaryExpr>(&on_condition->node);
            bin != nullptr && bin->op == BinaryOp::EQ && bin->left != nullptr &&
            bin->right != nullptr) {
            const Expr* lk = nullptr;
            const Expr* rk = nullptr;
            if (expr_is_column_in_schema(*bin->left, left_schema) &&
                expr_is_column_in_schema(*bin->right, right_schema)) {
                lk = bin->left.get();
                rk = bin->right.get();
            } else if (expr_is_column_in_schema(*bin->right, left_schema) &&
                       expr_is_column_in_schema(*bin->left, right_schema)) {
                lk = bin->right.get();
                rk = bin->left.get();
            }

            if (lk != nullptr && rk != nullptr) {
                const bool swap = (join_type == JoinType::INNER && lrows < rrows);
                const double build_rows = swap ? lrows : rrows;
                const double probe_rows = swap ? rrows : lrows;
                const double hash_startup = build_rows * CostConstants::HASH_BUILD_COST;
                const double hash_total = hash_startup + probe_rows * CostConstants::HASH_PROBE_COST;

                const double jsel =
                    estimate_join_selectivity(left_schema, lk, right_schema, rk);
                const double est_out = std::max(
                    (join_type == JoinType::LEFT) ? lrows
                    : (join_type == JoinType::RIGHT) ? rrows
                                                     : 1.0,
                    lrows * rrows * jsel);

                if (hash_total <= nl_cost) {
                    choice.strategy = JoinStrategy::HASH_JOIN;
                    choice.swap_build_probe = swap;
                    choice.left_key = lk;
                    choice.right_key = rk;
                    choice.cost.startup_cost = hash_startup;
                    choice.cost.total_cost = hash_total;
                    choice.cost.estimated_rows = est_out;
                } else {
                    choice.cost.estimated_rows = est_out;
                }
            }
        }
    }

    return choice;
}

std::vector<std::size_t> Optimizer::order_inner_joins_dp(
    const std::vector<JoinNode>& nodes, const std::vector<JoinEdge>& edges) const
{
    const std::size_t n = nodes.size();
    std::vector<std::size_t> default_order;
    default_order.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        default_order.push_back(i);
    }
    if (n <= 1) {
        return default_order;
    }

    auto edge_selectivity_between = [&](std::size_t mask, std::size_t next_idx) -> double {
        double sel = 1.0;
        bool connected = false;
        for (const auto& e : edges) {
            if ((e.left_node == next_idx && ((mask >> e.right_node) & 1U)) ||
                (e.right_node == next_idx && ((mask >> e.left_node) & 1U))) {
                sel *= e.selectivity;
                connected = true;
            }
        }
        return connected ? clamp_sel(sel) : 1.0;
    };

    auto has_equi_edge_to = [&](std::size_t mask, std::size_t next_idx) -> bool {
        for (const auto& e : edges) {
            if (!e.is_equi_join) continue;
            if ((e.left_node == next_idx && ((mask >> e.right_node) & 1U)) ||
                (e.right_node == next_idx && ((mask >> e.left_node) & 1U))) {
                return true;
            }
        }
        return false;
    };

    if (n > 8) {
        // Greedy left-deep ordering for large join blocks.
        std::vector<std::size_t> order;
        order.reserve(n);
        std::vector<bool> used(n, false);
        std::size_t first = 0;
        for (std::size_t i = 1; i < n; ++i) {
            if (nodes[i].estimated_rows < nodes[first].estimated_rows) {
                first = i;
            }
        }
        used[first] = true;
        order.push_back(first);
        double cur_rows = std::max(1.0, nodes[first].estimated_rows);

        for (std::size_t step = 1; step < n; ++step) {
            std::size_t best_next = n;
            bool best_has_edge = false;
            double best_cost = std::numeric_limits<double>::infinity();
            for (std::size_t j = 0; j < n; ++j) {
                if (used[j]) continue;
                bool connected = false;
                double sel = 1.0;
                for (const auto& e : edges) {
                    if ((e.left_node == j && used[e.right_node]) ||
                        (e.right_node == j && used[e.left_node])) {
                        connected = connected || e.is_equi_join;
                        sel *= e.selectivity;
                    }
                }
                const double rrows = std::max(1.0, nodes[j].estimated_rows);
                const double jcost = connected
                                         ? (std::min(cur_rows, rrows) * CostConstants::HASH_BUILD_COST +
                                            std::max(cur_rows, rrows) * CostConstants::HASH_PROBE_COST)
                                         : (cur_rows * rrows * CostConstants::CPU_OPERATOR_COST);
                if (best_next == n || (connected && !best_has_edge) ||
                    (connected == best_has_edge && jcost < best_cost)) {
                    best_next = j;
                    best_has_edge = connected;
                    best_cost = jcost;
                    (void)sel;
                }
            }
            used[best_next] = true;
            order.push_back(best_next);
            double sel = 1.0;
            for (const auto& e : edges) {
                if ((e.left_node == best_next && used[e.right_node]) ||
                    (e.right_node == best_next && used[e.left_node])) {
                    sel *= e.selectivity;
                }
            }
            cur_rows = std::max(1.0, cur_rows * std::max(1.0, nodes[best_next].estimated_rows) *
                                         clamp_sel(sel));
        }
        return order;
    }

    // Exact System-R left-deep DP over bitmasks for 2 <= N <= 8.
    struct DpState {
        double cost{std::numeric_limits<double>::infinity()};
        double rows{1.0};
        std::size_t prev_mask{0};
        std::size_t last_node{0};
        bool valid{false};
    };

    const std::size_t total_masks = std::size_t{1} << n;
    std::vector<DpState> dp(total_masks);

    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t m = std::size_t{1} << i;
        dp[m].valid = true;
        dp[m].cost = nodes[i].scan_cost;
        dp[m].rows = std::max(1.0, nodes[i].estimated_rows);
        dp[m].prev_mask = 0;
        dp[m].last_node = i;
    }

    for (std::size_t mask = 1; mask < total_masks; ++mask) {
        // Count bits
        std::size_t bits = 0;
        for (std::size_t tmp = mask; tmp != 0; tmp &= (tmp - 1)) {
            ++bits;
        }
        if (bits < 2) {
            continue;
        }
        for (std::size_t j = 0; j < n; ++j) {
            const std::size_t right_bit = std::size_t{1} << j;
            if ((mask & right_bit) == 0) {
                continue;
            }
            const std::size_t left_mask = mask ^ right_bit;
            if (!dp[left_mask].valid) {
                continue;
            }
            const double lrows = dp[left_mask].rows;
            const double rrows = std::max(1.0, nodes[j].estimated_rows);
            const bool equi = has_equi_edge_to(left_mask, j);
            const double sel = edge_selectivity_between(left_mask, j);
            const double join_cost =
                equi ? (std::min(lrows, rrows) * CostConstants::HASH_BUILD_COST +
                        std::max(lrows, rrows) * CostConstants::HASH_PROBE_COST)
                     : (lrows * rrows * CostConstants::CPU_OPERATOR_COST);
            const double cand_cost = dp[left_mask].cost + nodes[j].scan_cost + join_cost;
            const double cand_rows = std::max(1.0, lrows * rrows * sel);

            const bool better =
                !dp[mask].valid ||
                (cand_cost < dp[mask].cost - 1e-9) ||
                (std::abs(cand_cost - dp[mask].cost) <= 1e-9 &&
                 (left_mask < dp[mask].prev_mask ||
                  (left_mask == dp[mask].prev_mask && j < dp[mask].last_node)));
            if (better) {
                dp[mask].valid = true;
                dp[mask].cost = cand_cost;
                dp[mask].rows = cand_rows;
                dp[mask].prev_mask = left_mask;
                dp[mask].last_node = j;
            }
        }
    }

    const std::size_t full_mask = total_masks - 1;
    std::vector<std::size_t> order;
    order.reserve(n);
    std::size_t cur = full_mask;
    while (cur != 0) {
        order.push_back(dp[cur].last_node);
        cur = dp[cur].prev_mask;
    }
    std::reverse(order.begin(), order.end());
    return order;
}

} // namespace tinydb::query
