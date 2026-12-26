#include "tinydb/query/executor.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_set>

#include "tinydb/common/serializer.hpp"
#include "tinydb/storage/slotted_page.hpp"
#include "tinydb/transaction/lock_manager.hpp"
#include "tinydb/transaction/mvcc.hpp"

namespace tinydb::query {

namespace {

[[nodiscard]] uint64_t table_oid(const TableInfo* table) noexcept
{
    return static_cast<uint64_t>(std::hash<std::string>{}(table->name));
}

inline constexpr std::size_t kInlinePayloadThreshold = 2048;
inline constexpr std::size_t kOverflowHeaderSize = 16;
inline constexpr std::size_t kOverflowChunkCapacity = PAGE_SIZE - kOverflowHeaderSize;

// Encodes an MVCC tuple; spills payloads > 2048 bytes into a WAL-logged overflow page chain.
Result<std::vector<std::byte>> encode_mvcc_tuple(ExecutionContext ctx,
                                                 transaction::MvccHeader hdr,
                                                 std::span<const std::byte> payload)
{
    if (payload.size() <= kInlinePayloadThreshold) {
        hdr.flags &= static_cast<uint16_t>(~transaction::MvccHeader::FLAG_OVERFLOW);
        return transaction::MvccManager::encode_tuple(hdr, payload);
    }

    const std::size_t num_chunks =
        (payload.size() + kOverflowChunkCapacity - 1) / kOverflowChunkCapacity;
    std::vector<PageID> page_ids;
    page_ids.reserve(num_chunks);
    std::vector<storage::WritePageGuard> guards;
    guards.reserve(num_chunks);

    for (std::size_t i = 0; i < num_chunks; ++i) {
        PageID pid = INVALID_PAGE_ID;
        auto g = ctx.buffer_pool->new_page(pid);
        if (!g) {
            return std::unexpected(g.error());
        }
        page_ids.push_back(pid);
        guards.push_back(std::move(*g));
    }

    std::size_t offset = 0;
    for (std::size_t i = 0; i < num_chunks; ++i) {
        const PageID next_pid = (i + 1 < num_chunks) ? page_ids[i + 1] : INVALID_PAGE_ID;
        const std::size_t chunk_len = std::min(payload.size() - offset, kOverflowChunkCapacity);
        std::array<std::byte, PAGE_SIZE> before{};
        auto& guard = guards[i];
        std::memset(guard.data().data(), 0, PAGE_SIZE);

        BinaryWriter w(guard.data());
        if (auto r = w.write_u64(INVALID_LSN); !r) return std::unexpected(r.error());
        if (auto r = w.write_u32(next_pid); !r) return std::unexpected(r.error());
        if (auto r = w.write_u16(static_cast<uint16_t>(chunk_len)); !r) {
            return std::unexpected(r.error());
        }
        if (auto r = w.write_u16(storage::PAGE_FLAG_OVERFLOW); !r) {
            return std::unexpected(r.error());
        }
        std::memcpy(guard.data().data() + kOverflowHeaderSize, payload.data() + offset, chunk_len);
        offset += chunk_len;

        if (ctx.txn != nullptr && ctx.txn_manager != nullptr) {
            auto lsn = ctx.txn_manager->log_page_write(*ctx.txn, page_ids[i], before,
                                                       guard.const_data());
            if (!lsn) {
                return std::unexpected(lsn.error());
            }
            storage::write_page_lsn(guard.data(), *lsn);
        }
    }

    std::array<std::byte, 8> stub{};
    BinaryWriter sw(stub);
    if (auto r = sw.write_u32(static_cast<uint32_t>(payload.size())); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = sw.write_u32(page_ids.front()); !r) {
        return std::unexpected(r.error());
    }

    hdr.flags |= transaction::MvccHeader::FLAG_OVERFLOW;
    return transaction::MvccManager::encode_tuple(hdr, stub);
}

// Reassembles tuple payload (inline or overflow chain) and deserializes it.
Result<Tuple> decode_mvcc_tuple(ExecutionContext ctx, std::span<const std::byte> raw)
{
    const auto hdr = transaction::MvccManager::decode_header(raw);
    const auto inline_payload = transaction::MvccManager::decode_payload(raw);
    if ((hdr.flags & transaction::MvccHeader::FLAG_OVERFLOW) == 0U) {
        return deserialize_tuple(inline_payload);
    }
    if (inline_payload.size() < 8) {
        return make_error(ErrorCode::CorruptPage, "Truncated overflow tuple stub");
    }

    BinaryReader sr(inline_payload);
    auto total_len = sr.read_u32();
    auto first_pid = sr.read_u32();
    if (!total_len || !first_pid) {
        return make_error(ErrorCode::CorruptPage, "Failed reading overflow tuple stub");
    }

    std::vector<std::byte> assembled;
    assembled.reserve(*total_len);
    PageID cur_pid = *first_pid;
    std::unordered_set<PageID> visited;

    while (assembled.size() < *total_len) {
        if (cur_pid == INVALID_PAGE_ID) {
            return make_error(ErrorCode::CorruptPage, "Truncated tuple overflow page chain");
        }
        if (!visited.insert(cur_pid).second) {
            return make_error(ErrorCode::CorruptPage, "Cycle detected in tuple overflow chain");
        }
        auto og = ctx.buffer_pool->fetch_page_read(cur_pid);
        if (!og) {
            return std::unexpected(og.error());
        }
        BinaryReader ordr(og->data());
        (void)ordr.read_u64(); // LSN
        auto next_pid = ordr.read_u32();
        auto chunk_len = ordr.read_u16();
        auto flags = ordr.read_u16();
        if (!next_pid || !chunk_len || !flags || *chunk_len > kOverflowChunkCapacity) {
            return make_error(ErrorCode::CorruptPage, "Corrupt tuple overflow page header");
        }
        const std::size_t to_copy =
            std::min<std::size_t>(*chunk_len, *total_len - assembled.size());
        assembled.insert(assembled.end(), og->data().begin() + kOverflowHeaderSize,
                         og->data().begin() + kOverflowHeaderSize +
                             static_cast<std::ptrdiff_t>(to_copy));
        cur_pid = *next_pid;
    }

    return deserialize_tuple(assembled);
}

void collect_overflow_pages(ExecutionContext ctx, std::span<const std::byte> raw,
                            std::vector<PageID>& out)
{
    const auto hdr = transaction::MvccManager::decode_header(raw);
    if ((hdr.flags & transaction::MvccHeader::FLAG_OVERFLOW) == 0U) {
        return;
    }
    const auto inline_payload = transaction::MvccManager::decode_payload(raw);
    if (inline_payload.size() < 8) {
        return;
    }
    BinaryReader sr(inline_payload);
    (void)sr.read_u32(); // total_len
    auto first_pid = sr.read_u32();
    if (!first_pid) {
        return;
    }
    PageID cur_pid = *first_pid;
    std::unordered_set<PageID> visited;
    while (cur_pid != INVALID_PAGE_ID && visited.insert(cur_pid).second) {
        out.push_back(cur_pid);
        auto og = ctx.buffer_pool->fetch_page_read(cur_pid);
        if (!og) {
            break;
        }
        BinaryReader ordr(og->data());
        (void)ordr.read_u64();
        auto next_pid = ordr.read_u32();
        if (!next_pid) {
            break;
        }
        cur_pid = *next_pid;
    }
}

[[nodiscard]] ExecutionContext make_exec_ctx(storage::BufferPool* bp, Catalog* cat,
                                             transaction::TransactionManager* tm,
                                             transaction::Transaction* txn)
{
    ExecutionContext ctx{bp, cat, tm, txn, {}};
    if (tm != nullptr) {
        ctx.snapshot = (txn != nullptr) ? tm->refresh_snapshot(*txn) : tm->current_snapshot();
    }
    return ctx;
}

// Helper to insert serialized tuple bytes into a table's heap page chain, allocating a new
// slotted page if necessary and logging all page/tuple mutations to WAL.
Result<RID> heap_insert_tuple(ExecutionContext ctx, TableInfo* table,
                              std::span<const std::byte> tuple_bytes)
{
    std::lock_guard<std::mutex> heap_lk(*table->heap_mutex);
    auto allocate_and_link_page = [&]() -> Result<PageID> {
        PageID new_pid = INVALID_PAGE_ID;
        {
            auto ng = ctx.buffer_pool->new_page(new_pid);
            if (!ng) {
                return std::unexpected(ng.error());
            }
            std::array<std::byte, PAGE_SIZE> before{};
            storage::SlottedPage sp(ng->data());
            sp.init(new_pid);
            sp.set_prev_page_id(table->last_heap_page_id);
            if (ctx.txn != nullptr && ctx.txn_manager != nullptr) {
                auto lsn = ctx.txn_manager->log_page_write(*ctx.txn, new_pid, before,
                                                           ng->const_data());
                if (!lsn) {
                    return std::unexpected(lsn.error());
                }
                sp.set_lsn(*lsn);
            }
        }

        if (table->last_heap_page_id != INVALID_PAGE_ID) {
            auto prev_g = ctx.buffer_pool->fetch_page_write(table->last_heap_page_id);
            if (!prev_g) {
                return std::unexpected(prev_g.error());
            }
            std::array<std::byte, PAGE_SIZE> before{};
            if (ctx.txn != nullptr && ctx.txn_manager != nullptr) {
                std::memcpy(before.data(), prev_g->const_data().data(), PAGE_SIZE);
            }
            storage::SlottedPage prev_sp(prev_g->data());
            prev_sp.set_next_page_id(new_pid);
            if (ctx.txn != nullptr && ctx.txn_manager != nullptr) {
                auto lsn = ctx.txn_manager->log_page_write(*ctx.txn, table->last_heap_page_id,
                                                           before, prev_g->const_data());
                if (!lsn) {
                    return std::unexpected(lsn.error());
                }
                prev_sp.set_lsn(*lsn);
            }
        }

        const PageID new_first =
            (table->first_heap_page_id != INVALID_PAGE_ID) ? table->first_heap_page_id : new_pid;
        if (auto res = ctx.catalog->update_table_heap_pages(*table, new_first, new_pid, ctx.txn);
            !res) {
            return std::unexpected(res.error());
        }
        return new_pid;
    };

    PageID target_pid = table->last_heap_page_id;
    if (target_pid == INVALID_PAGE_ID) {
        auto pid_res = allocate_and_link_page();
        if (!pid_res) {
            return std::unexpected(pid_res.error());
        }
        target_pid = *pid_res;
    }

    // Try inserting into the current tail heap page.
    {
        auto guard = ctx.buffer_pool->fetch_page_write(target_pid);
        if (!guard) {
            return std::unexpected(guard.error());
        }
        storage::SlottedPage sp(guard->data());
        auto slot = sp.insert_tuple(tuple_bytes);
        if (slot) {
            if (ctx.txn != nullptr && ctx.txn_manager != nullptr) {
                auto lsn = ctx.txn_manager->log_insert(*ctx.txn, target_pid, *slot, tuple_bytes);
                if (!lsn) {
                    return std::unexpected(lsn.error());
                }
                sp.set_lsn(*lsn);
            }
            return RID{target_pid, *slot};
        }
        if (slot.error().code != ErrorCode::OutOfMemory) {
            return std::unexpected(slot.error());
        }
    }

    // Tail page full: allocate a fresh heap page and insert there.
    auto pid_res = allocate_and_link_page();
    if (!pid_res) {
        return std::unexpected(pid_res.error());
    }
    target_pid = *pid_res;

    auto guard = ctx.buffer_pool->fetch_page_write(target_pid);
    if (!guard) {
        return std::unexpected(guard.error());
    }
    storage::SlottedPage sp(guard->data());
    auto slot = sp.insert_tuple(tuple_bytes);
    if (!slot) {
        return std::unexpected(slot.error());
    }
    if (ctx.txn != nullptr && ctx.txn_manager != nullptr) {
        auto lsn = ctx.txn_manager->log_insert(*ctx.txn, target_pid, *slot, tuple_bytes);
        if (!lsn) {
            return std::unexpected(lsn.error());
        }
        sp.set_lsn(*lsn);
    }
    return RID{target_pid, *slot};
}

index::BPlusTree open_index_tree(ExecutionContext ctx, TableInfo* table, std::size_t idx_pos)
{
    const IndexInfo& info = table->indexes[idx_pos];
    const PageID root_pid =
        (ctx.catalog != nullptr) ? ctx.catalog->get_index_root_page(table->name, idx_pos)
                                 : info.root_page_id;
    auto on_root = [ctx, table, idx_pos](PageID new_root) -> Result<void> {
        return ctx.catalog->update_index_root(*table, idx_pos, new_root, ctx.txn);
    };
    return index::BPlusTree(ctx.buffer_pool, root_pid, info.key_type, info.is_unique,
                            ctx.txn_manager, std::move(on_root), 0, info.tree_latch);
}

Result<std::optional<RID>> resolve_forwarded_rid(ExecutionContext ctx, RID rid)
{
    constexpr int kMaxForwardHops = 64;
    for (int hop = 0; hop < kMaxForwardHops; ++hop) {
        auto guard = ctx.buffer_pool->fetch_page_read(rid.page_id);
        if (!guard) {
            return std::unexpected(guard.error());
        }
        storage::ConstSlottedPage sp(guard->data());
        if (sp.is_slot_deleted(rid.slot_id)) {
            return std::optional<RID>{std::nullopt};
        }
        if (!sp.is_slot_forwarded(rid.slot_id)) {
            return std::optional<RID>{rid};
        }
        auto next_rid = sp.forwarded_rid(rid.slot_id);
        if (!next_rid) {
            return make_error(ErrorCode::CorruptPage, "Forwarded slot missing target RID");
        }
        rid = *next_rid;
    }
    return make_error(ErrorCode::CorruptPage, "Forwarding pointer chain exceeded maximum hops");
}

Result<void> remove_index_entry(ExecutionContext ctx, index::BPlusTree& tree, const Value& key,
                                RID target_rid)
{
    auto removed = tree.remove(key, target_rid, ctx.txn);
    if (!removed) {
        return std::unexpected(removed.error());
    }
    if (*removed) {
        return {};
    }

    // If target_rid was reached via a forwarding pointer, the B+ Tree may still hold
    // an earlier RID in the forwarding chain.
    auto candidates = tree.find_all(key);
    if (!candidates) {
        return std::unexpected(candidates.error());
    }
    for (const RID cand : *candidates) {
        auto resolved = resolve_forwarded_rid(ctx, cand);
        if (!resolved) {
            return std::unexpected(resolved.error());
        }
        if (resolved->has_value() && **resolved == target_rid) {
            auto r2 = tree.remove(key, cand, ctx.txn);
            if (!r2) {
                return std::unexpected(r2.error());
            }
            return {};
        }
    }
    return {};
}

std::string expr_display_name(const Expr& expr)
{
    if (const auto* col = std::get_if<ColumnRefExpr>(&expr.node)) {
        return col->column_name;
    }
    if (const auto* lit = std::get_if<LiteralExpr>(&expr.node)) {
        return value_to_string(lit->value);
    }
    return "expr";
}

// Flattens top-level AND conjuncts from a WHERE expression.
void collect_and_conjuncts(const Expr* expr, std::vector<const Expr*>& out)
{
    if (expr == nullptr) {
        return;
    }
    if (const auto* bin = std::get_if<BinaryExpr>(&expr->node); bin != nullptr && bin->op == BinaryOp::AND) {
        collect_and_conjuncts(bin->left.get(), out);
        collect_and_conjuncts(bin->right.get(), out);
        return;
    }
    out.push_back(expr);
}

BinaryOp flip_comparison(BinaryOp op) noexcept
{
    switch (op) {
    case BinaryOp::LT:
        return BinaryOp::GT;
    case BinaryOp::LTE:
        return BinaryOp::GTE;
    case BinaryOp::GT:
        return BinaryOp::LT;
    case BinaryOp::GTE:
        return BinaryOp::LTE;
    default:
        return op;
    }
}

struct IndexPlan {
    IndexInfo index;
    std::optional<Value> low;
    std::optional<Value> high;
    bool low_inclusive{true};
    bool high_inclusive{true};
};

std::optional<IndexPlan> extract_index_plan(const TableInfo* table, const Expr* where_clause)
{
    if (where_clause == nullptr || table->indexes.empty()) {
        return std::nullopt;
    }
    std::vector<const Expr*> conjuncts;
    collect_and_conjuncts(where_clause, conjuncts);

    // Try each index in the table; prefer equality match over range match.
    std::optional<IndexPlan> best_range;

    for (const auto& idx : table->indexes) {
        std::optional<Value> low;
        std::optional<Value> high;
        bool low_inc = true;
        bool high_inc = true;
        bool matched_eq = false;
        bool matched_any = false;

        for (const Expr* conj : conjuncts) {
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
                effective_op = flip_comparison(bin->op);
            } else {
                continue;
            }

            auto col_idx = table->find_column(col_ref->column_name);
            if (!col_idx || *col_idx != idx.column_index) {
                continue;
            }

            // Evaluate constant RHS expression (no tuple needed).
            auto val_res = evaluate_expr(*val_expr, nullptr, nullptr);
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

        if (matched_eq) {
            return IndexPlan{idx, std::move(low), std::move(high), low_inc, high_inc};
        }
        if (matched_any && !best_range.has_value()) {
            best_range = IndexPlan{idx, std::move(low), std::move(high), low_inc, high_inc};
        }
    }

    return best_range;
}

bool checked_add(int64_t a, int64_t b, int64_t& out) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_add_overflow(a, b, &out);
#else
    if ((b > 0 && a > std::numeric_limits<int64_t>::max() - b) ||
        (b < 0 && a < std::numeric_limits<int64_t>::min() - b)) {
        return true;
    }
    out = a + b;
    return false;
#endif
}

bool checked_sub(int64_t a, int64_t b, int64_t& out) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_sub_overflow(a, b, &out);
#else
    if ((b < 0 && a > std::numeric_limits<int64_t>::max() + b) ||
        (b > 0 && a < std::numeric_limits<int64_t>::min() + b)) {
        return true;
    }
    out = a - b;
    return false;
#endif
}

bool checked_mul(int64_t a, int64_t b, int64_t& out) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_mul_overflow(a, b, &out);
#else
    if (a > 0) {
        if (b > 0) {
            if (a > std::numeric_limits<int64_t>::max() / b) {
                return true;
            }
        } else {
            if (b < std::numeric_limits<int64_t>::min() / a) {
                return true;
            }
        }
    } else {
        if (b > 0) {
            if (a < std::numeric_limits<int64_t>::min() / b) {
                return true;
            }
        } else if (a != 0) {
            if (b < std::numeric_limits<int64_t>::max() / a) {
                return true;
            }
        }
    }
    out = a * b;
    return false;
#endif
}

} // namespace

// ---- Expression Evaluator ----

Result<Value> evaluate_expr(const Expr& expr, const TableInfo* schema, const Tuple* tuple)
{
    if (const auto* lit = std::get_if<LiteralExpr>(&expr.node)) {
        return lit->value;
    }

    if (const auto* col = std::get_if<ColumnRefExpr>(&expr.node)) {
        if (schema == nullptr || tuple == nullptr) {
            return make_error(ErrorCode::SemanticError,
                              "Column reference '" + col->column_name +
                                  "' is not valid in constant context");
        }
        if (!col->table_name.empty() &&
            to_lower_ascii(col->table_name) != to_lower_ascii(schema->name)) {
            return make_error(ErrorCode::SemanticError,
                              "Unknown table qualifier '" + col->table_name + "'");
        }
        auto idx = schema->find_column(col->column_name);
        if (!idx) {
            return make_error(ErrorCode::SemanticError,
                              "Unknown column '" + col->column_name + "' in table '" +
                                  schema->name + "'");
        }
        if (*idx >= tuple->size()) {
            return make_error(ErrorCode::CorruptPage, "Tuple column count shorter than schema");
        }
        return (*tuple)[*idx];
    }

    if (const auto* un = std::get_if<UnaryExpr>(&expr.node)) {
        auto val = evaluate_expr(*un->operand, schema, tuple);
        if (!val) {
            return val;
        }
        switch (un->op) {
        case UnaryOp::IS_NULL:
            return Value{is_null(*val)};
        case UnaryOp::IS_NOT_NULL:
            return Value{!is_null(*val)};
        case UnaryOp::NOT:
            if (is_null(*val)) {
                return Value{std::monostate{}};
            }
            if (const auto* b = std::get_if<bool>(&*val)) {
                return Value{!*b};
            }
            return make_error(ErrorCode::SemanticError, "NOT requires boolean operand");
        case UnaryOp::NEGATE:
            if (is_null(*val)) {
                return Value{std::monostate{}};
            }
            if (const auto* i = std::get_if<int64_t>(&*val)) {
                if (*i == std::numeric_limits<int64_t>::min()) {
                    return make_error(ErrorCode::InvalidArgument,
                                      "Integer overflow in unary '-'");
                }
                return Value{-*i};
            }
            if (const auto* d = std::get_if<double>(&*val)) {
                return Value{-*d};
            }
            return make_error(ErrorCode::SemanticError, "Unary '-' requires numeric operand");
        case UnaryOp::PLUS:
            if (is_null(*val) || std::holds_alternative<int64_t>(*val) ||
                std::holds_alternative<double>(*val)) {
                return *val;
            }
            return make_error(ErrorCode::SemanticError, "Unary '+' requires numeric operand");
        }
    }

    if (const auto* bin = std::get_if<BinaryExpr>(&expr.node)) {
        // Logical AND / OR with 3-valued SQL logic and short-circuiting.
        if (bin->op == BinaryOp::AND || bin->op == BinaryOp::OR) {
            auto to_tribool = [](const Value& v) -> Result<std::optional<bool>> {
                if (is_null(v)) return std::optional<bool>{std::nullopt};
                if (const auto* b = std::get_if<bool>(&v)) return std::optional<bool>{*b};
                return make_error(ErrorCode::SemanticError,
                                  "Logical operator requires boolean operands");
            };

            auto lv = evaluate_expr(*bin->left, schema, tuple);
            if (!lv) return lv;
            auto lb = to_tribool(*lv);
            if (!lb) return std::unexpected(lb.error());

            if (bin->op == BinaryOp::AND && lb->has_value() && !**lb) {
                return Value{false};
            }
            if (bin->op == BinaryOp::OR && lb->has_value() && **lb) {
                return Value{true};
            }

            auto rv = evaluate_expr(*bin->right, schema, tuple);
            if (!rv) return rv;
            auto rb = to_tribool(*rv);
            if (!rb) return std::unexpected(rb.error());

            if (bin->op == BinaryOp::AND) {
                if (rb->has_value() && !**rb) {
                    return Value{false};
                }
                if (lb->has_value() && rb->has_value()) {
                    return Value{**lb && **rb};
                }
                return Value{std::monostate{}};
            } else {
                if (rb->has_value() && **rb) {
                    return Value{true};
                }
                if (lb->has_value() && rb->has_value()) {
                    return Value{**lb || **rb};
                }
                return Value{std::monostate{}};
            }
        }

        auto lv = evaluate_expr(*bin->left, schema, tuple);
        if (!lv) return lv;
        auto rv = evaluate_expr(*bin->right, schema, tuple);
        if (!rv) return rv;

        if (is_null(*lv) || is_null(*rv)) {
            return Value{std::monostate{}};
        }

        // Comparison operators
        if (bin->op == BinaryOp::EQ || bin->op == BinaryOp::NEQ || bin->op == BinaryOp::LT ||
            bin->op == BinaryOp::LTE || bin->op == BinaryOp::GT || bin->op == BinaryOp::GTE) {
            auto cmp = compare_values(*lv, *rv);
            if (!cmp) {
                return make_error(ErrorCode::SemanticError,
                                  "Incompatible types in comparison: " +
                                      std::string(data_type_to_string(value_type(*lv))) + " vs " +
                                      std::string(data_type_to_string(value_type(*rv))));
            }
            switch (bin->op) {
            case BinaryOp::EQ:
                return Value{*cmp == 0};
            case BinaryOp::NEQ:
                return Value{*cmp != 0};
            case BinaryOp::LT:
                return Value{*cmp < 0};
            case BinaryOp::LTE:
                return Value{*cmp <= 0};
            case BinaryOp::GT:
                return Value{*cmp > 0};
            case BinaryOp::GTE:
                return Value{*cmp >= 0};
            default:
                break;
            }
        }

        // Arithmetic operators (+, -, *, /, %)
        const bool l_int = std::holds_alternative<int64_t>(*lv);
        const bool r_int = std::holds_alternative<int64_t>(*rv);
        const bool l_num = l_int || std::holds_alternative<double>(*lv);
        const bool r_num = r_int || std::holds_alternative<double>(*rv);

        if (l_int && r_int) {
            const int64_t a = std::get<int64_t>(*lv);
            const int64_t b = std::get<int64_t>(*rv);
            int64_t out = 0;
            switch (bin->op) {
            case BinaryOp::ADD:
                if (checked_add(a, b, out)) {
                    return make_error(ErrorCode::InvalidArgument, "Integer overflow in '+'");
                }
                return Value{out};
            case BinaryOp::SUB:
                if (checked_sub(a, b, out)) {
                    return make_error(ErrorCode::InvalidArgument, "Integer overflow in '-'");
                }
                return Value{out};
            case BinaryOp::MUL:
                if (checked_mul(a, b, out)) {
                    return make_error(ErrorCode::InvalidArgument, "Integer overflow in '*'");
                }
                return Value{out};
            case BinaryOp::DIV:
                if (b == 0) {
                    return make_error(ErrorCode::InvalidArgument, "Division by zero");
                }
                if (a == std::numeric_limits<int64_t>::min() && b == -1) {
                    return make_error(ErrorCode::InvalidArgument, "Integer overflow in '/'");
                }
                return Value{a / b};
            case BinaryOp::MOD:
                if (b == 0) {
                    return make_error(ErrorCode::InvalidArgument, "Modulo by zero");
                }
                if (a == std::numeric_limits<int64_t>::min() && b == -1) {
                    return make_error(ErrorCode::InvalidArgument, "Integer overflow in '%'");
                }
                return Value{a % b};
            default:
                break;
            }
        } else if (l_num && r_num) {
            const double a =
                l_int ? static_cast<double>(std::get<int64_t>(*lv)) : std::get<double>(*lv);
            const double b =
                r_int ? static_cast<double>(std::get<int64_t>(*rv)) : std::get<double>(*rv);
            switch (bin->op) {
            case BinaryOp::ADD:
                return Value{a + b};
            case BinaryOp::SUB:
                return Value{a - b};
            case BinaryOp::MUL:
                return Value{a * b};
            case BinaryOp::DIV:
                if (b == 0.0) {
                    return make_error(ErrorCode::InvalidArgument, "Division by zero");
                }
                return Value{a / b};
            case BinaryOp::MOD:
                if (b == 0.0) {
                    return make_error(ErrorCode::InvalidArgument, "Modulo by zero");
                }
                return Value{std::fmod(a, b)};
            default:
                break;
            }
        }

        // String concatenation with '+'
        if (bin->op == BinaryOp::ADD && std::holds_alternative<std::string>(*lv) &&
            std::holds_alternative<std::string>(*rv)) {
            return Value{std::get<std::string>(*lv) + std::get<std::string>(*rv)};
        }

        return make_error(ErrorCode::SemanticError,
                          "Unsupported operand types for binary operator");
    }

    return make_error(ErrorCode::InvalidArgument, "Invalid expression node");
}

// ---- SeqScanExecutor ----

SeqScanExecutor::SeqScanExecutor(ExecutionContext ctx, std::shared_ptr<const TableInfo> table)
    : ctx_(ctx), table_(std::move(table))
{
    columns_.reserve(table_->columns.size());
    for (const auto& c : table_->columns) {
        columns_.push_back(c.name);
    }
}

Result<void> SeqScanExecutor::init()
{
    current_page_id_ = (ctx_.catalog != nullptr)
                           ? ctx_.catalog->get_table_first_heap_page(table_->name)
                           : table_->first_heap_page_id;
    current_slot_ = 0;
    last_rid_ = RID{};
    if (ctx_.txn_manager != nullptr && ctx_.txn != nullptr) {
        const uint64_t oid = table_oid(table_.get());
        if (auto lk = ctx_.txn_manager->lock_manager().lock(
                ctx_.txn->txn_id, transaction::LockResource::table(oid),
                transaction::LockMode::IS);
            !lk) {
            return std::unexpected(lk.error());
        }
        if (ctx_.txn->isolation_level == transaction::IsolationLevel::SERIALIZABLE) {
            ctx_.txn_manager->mvcc_manager().record_siread_table(ctx_.txn->txn_id, oid);
        }
    }
    return {};
}

Result<std::optional<Tuple>> SeqScanExecutor::next()
{
    while (current_page_id_ != INVALID_PAGE_ID) {
        auto guard = ctx_.buffer_pool->fetch_page_read(current_page_id_);
        if (!guard) {
            return std::unexpected(guard.error());
        }
        storage::ConstSlottedPage sp(guard->data());
        const uint16_t count = sp.slot_count();

        while (current_slot_ < count) {
            const SlotID sid = current_slot_++;
            if (sp.is_slot_deleted(sid) || sp.is_slot_forwarded(sid)) {
                continue;
            }
            auto raw = sp.get_tuple(sid);
            if (!raw) {
                return std::unexpected(raw.error());
            }
            const auto hdr = transaction::MvccManager::decode_header(*raw);
            if (ctx_.txn_manager != nullptr &&
                !ctx_.txn_manager->mvcc_manager().is_visible(hdr, ctx_.snapshot)) {
                if (ctx_.txn != nullptr &&
                    ctx_.txn->isolation_level == transaction::IsolationLevel::SERIALIZABLE) {
                    if (hdr.xmin != 0 && hdr.xmin != ctx_.txn->txn_id) {
                        ctx_.txn_manager->mvcc_manager().on_read_newer_version(ctx_.txn->txn_id,
                                                                               hdr.xmin);
                    }
                    if (hdr.xmax != INVALID_TXN_ID && hdr.xmax != ctx_.txn->txn_id) {
                        ctx_.txn_manager->mvcc_manager().on_read_newer_version(ctx_.txn->txn_id,
                                                                               hdr.xmax);
                    }
                }
                continue;
            }
            const RID rid{current_page_id_, sid};
            if (ctx_.txn_manager != nullptr && ctx_.txn != nullptr &&
                ctx_.txn->isolation_level == transaction::IsolationLevel::SERIALIZABLE) {
                ctx_.txn_manager->mvcc_manager().record_siread_tuple(ctx_.txn->txn_id, rid);
            }
            auto tuple = decode_mvcc_tuple(ctx_, *raw);
            if (!tuple) {
                return std::unexpected(tuple.error());
            }
            last_rid_ = rid;
            return std::move(*tuple);
        }

        current_page_id_ = sp.next_page_id();
        current_slot_ = 0;
    }
    return std::nullopt;
}

// ---- IndexScanExecutor ----

IndexScanExecutor::IndexScanExecutor(ExecutionContext ctx, std::shared_ptr<const TableInfo> table,
                                     IndexInfo index_info, std::optional<Value> low,
                                     std::optional<Value> high, bool low_inclusive,
                                     bool high_inclusive)
    : ctx_(ctx)
    , table_(std::move(table))
    , index_info_(std::move(index_info))
    , low_(std::move(low))
    , high_(std::move(high))
    , low_inclusive_(low_inclusive)
    , high_inclusive_(high_inclusive)
{
    columns_.reserve(table_->columns.size());
    for (const auto& c : table_->columns) {
        columns_.push_back(c.name);
    }
}

Result<void> IndexScanExecutor::init()
{
    PageID root_pid = index_info_.root_page_id;
    if (ctx_.catalog != nullptr) {
        for (std::size_t i = 0; i < table_->indexes.size(); ++i) {
            if (table_->indexes[i].name == index_info_.name) {
                root_pid = ctx_.catalog->get_index_root_page(table_->name, i);
                break;
            }
        }
    }
    tree_ = std::make_unique<index::BPlusTree>(ctx_.buffer_pool, root_pid,
                                               index_info_.key_type, index_info_.is_unique,
                                               ctx_.txn_manager, index::BPlusTree::RootChangeCallback{},
                                               0, index_info_.tree_latch);
    iter_ = tree_->range_scan(low_, high_, low_inclusive_, high_inclusive_);
    last_rid_ = RID{};
    if (ctx_.txn_manager != nullptr && ctx_.txn != nullptr) {
        const uint64_t oid = table_oid(table_.get());
        if (auto lk = ctx_.txn_manager->lock_manager().lock(
                ctx_.txn->txn_id, transaction::LockResource::table(oid),
                transaction::LockMode::IS);
            !lk) {
            return std::unexpected(lk.error());
        }
        if (ctx_.txn->isolation_level == transaction::IsolationLevel::SERIALIZABLE) {
            ctx_.txn_manager->mvcc_manager().record_siread_table(ctx_.txn->txn_id, oid);
        }
    }
    return {};
}

Result<std::optional<Tuple>> IndexScanExecutor::next()
{
    while (true) {
        auto entry = iter_.next();
        if (!entry) {
            return std::unexpected(entry.error());
        }
        if (!entry->has_value()) {
            return std::nullopt;
        }
        auto resolved = resolve_forwarded_rid(ctx_, (*entry)->rid);
        if (!resolved) {
            return std::unexpected(resolved.error());
        }
        if (!resolved->has_value()) {
            continue;
        }
        const RID head_rid = **resolved;
        RID cur_rid = head_rid;
        std::unordered_set<RID, transaction::RIDHash> visited_versions;
        while (cur_rid.is_valid() && visited_versions.insert(cur_rid).second) {
            auto guard = ctx_.buffer_pool->fetch_page_read(cur_rid.page_id);
            if (!guard) {
                return std::unexpected(guard.error());
            }
            storage::ConstSlottedPage sp(guard->data());
            if (sp.is_slot_deleted(cur_rid.slot_id) || sp.is_slot_forwarded(cur_rid.slot_id)) {
                break;
            }
            auto raw = sp.get_tuple(cur_rid.slot_id);
            if (!raw) {
                return std::unexpected(raw.error());
            }
            const auto hdr = transaction::MvccManager::decode_header(*raw);
            if (ctx_.txn_manager == nullptr ||
                ctx_.txn_manager->mvcc_manager().is_visible(hdr, ctx_.snapshot)) {
                if (ctx_.txn_manager != nullptr && ctx_.txn != nullptr &&
                    ctx_.txn->isolation_level == transaction::IsolationLevel::SERIALIZABLE) {
                    ctx_.txn_manager->mvcc_manager().record_siread_tuple(ctx_.txn->txn_id,
                                                                         head_rid);
                }
                auto tuple = decode_mvcc_tuple(ctx_, *raw);
                if (!tuple) {
                    return std::unexpected(tuple.error());
                }
                // Always report the head RID so parent DML executors update/delete the head slot.
                last_rid_ = head_rid;
                return std::move(*tuple);
            }
            if (ctx_.txn_manager != nullptr && ctx_.txn != nullptr &&
                ctx_.txn->isolation_level == transaction::IsolationLevel::SERIALIZABLE) {
                if (hdr.xmin != 0 && hdr.xmin != ctx_.txn->txn_id) {
                    ctx_.txn_manager->mvcc_manager().on_read_newer_version(ctx_.txn->txn_id,
                                                                           hdr.xmin);
                }
                if (hdr.xmax != INVALID_TXN_ID && hdr.xmax != ctx_.txn->txn_id) {
                    ctx_.txn_manager->mvcc_manager().on_read_newer_version(ctx_.txn->txn_id,
                                                                           hdr.xmax);
                }
            }
            cur_rid = hdr.prev_version_rid;
        }
    }
}

// ---- FilterExecutor ----

FilterExecutor::FilterExecutor(std::unique_ptr<Executor> child,
                               std::shared_ptr<const TableInfo> schema, const Expr* predicate)
    : child_(std::move(child)), schema_(std::move(schema)), predicate_(predicate)
{}

Result<void> FilterExecutor::init() { return child_->init(); }

Result<std::optional<Tuple>> FilterExecutor::next()
{
    while (true) {
        auto row = child_->next();
        if (!row || !row->has_value()) {
            return row;
        }
        if (predicate_ == nullptr) {
            return row;
        }
        auto val = evaluate_expr(*predicate_, schema_.get(), &**row);
        if (!val) {
            return std::unexpected(val.error());
        }
        if (const auto* b = std::get_if<bool>(&*val); b != nullptr && *b) {
            return row;
        }
        if (!is_null(*val) && !std::holds_alternative<bool>(*val)) {
            return make_error(ErrorCode::SemanticError,
                              "WHERE predicate must evaluate to a boolean");
        }
    }
}

// ---- ProjectExecutor ----

ProjectExecutor::ProjectExecutor(std::unique_ptr<Executor> child,
                                 std::shared_ptr<const TableInfo> schema,
                                 const std::vector<SelectItem>& select_list)
    : child_(std::move(child)), schema_(std::move(schema)), select_list_(select_list)
{
    for (const auto& item : select_list_) {
        if (item.is_star) {
            for (const auto& col : schema_->columns) {
                columns_.push_back(col.name);
            }
        } else if (item.alias.has_value()) {
            columns_.push_back(*item.alias);
        } else {
            columns_.push_back(expr_display_name(*item.expr));
        }
    }
}

Result<void> ProjectExecutor::init() { return child_->init(); }

Result<std::optional<Tuple>> ProjectExecutor::next()
{
    auto row = child_->next();
    if (!row || !row->has_value()) {
        return row;
    }

    Tuple projected;
    projected.reserve(columns_.size());
    for (const auto& item : select_list_) {
        if (item.is_star) {
            for (const auto& val : **row) {
                projected.push_back(val);
            }
        } else {
            auto val = evaluate_expr(*item.expr, schema_.get(), &**row);
            if (!val) {
                return std::unexpected(val.error());
            }
            projected.push_back(std::move(*val));
        }
    }
    return projected;
}

// ---- SortExecutor ----

SortExecutor::SortExecutor(std::unique_ptr<Executor> child,
                           std::shared_ptr<const TableInfo> schema,
                           std::vector<OrderByItem> order_by)
    : child_(std::move(child)), schema_(std::move(schema)), order_by_(std::move(order_by))
{}

Result<void> SortExecutor::init()
{
    sort_keys_.clear();
    sorted_rows_.clear();
    cursor_ = 0;

    for (const auto& item : order_by_) {
        auto idx = schema_->find_column(item.column_name);
        if (!idx) {
            return make_error(ErrorCode::SemanticError,
                              "Unknown ORDER BY column '" + item.column_name + "'");
        }
        sort_keys_.emplace_back(*idx, item.ascending);
    }

    if (auto res = child_->init(); !res) {
        return res;
    }
    while (true) {
        auto row = child_->next();
        if (!row) {
            return std::unexpected(row.error());
        }
        if (!row->has_value()) {
            break;
        }
        sorted_rows_.push_back(std::move(**row));
    }

    std::stable_sort(sorted_rows_.begin(), sorted_rows_.end(),
                     [this](const Tuple& a, const Tuple& b) {
                         for (const auto& [col_idx, asc] : sort_keys_) {
                             const int cmp = compare_keys(a[col_idx], b[col_idx]);
                             if (cmp != 0) {
                                 return asc ? (cmp < 0) : (cmp > 0);
                             }
                         }
                         return false;
                     });
    return {};
}

Result<std::optional<Tuple>> SortExecutor::next()
{
    if (cursor_ >= sorted_rows_.size()) {
        return std::nullopt;
    }
    return std::move(sorted_rows_[cursor_++]);
}

// ---- LimitExecutor ----

LimitExecutor::LimitExecutor(std::unique_ptr<Executor> child, uint64_t limit)
    : child_(std::move(child)), limit_(limit)
{}

Result<void> LimitExecutor::init()
{
    emitted_ = 0;
    return child_->init();
}

Result<std::optional<Tuple>> LimitExecutor::next()
{
    if (emitted_ >= limit_) {
        return std::nullopt;
    }
    auto row = child_->next();
    if (!row || !row->has_value()) {
        return row;
    }
    ++emitted_;
    return row;
}

// ---- InsertExecutor ----

InsertExecutor::InsertExecutor(ExecutionContext ctx, std::shared_ptr<TableInfo> table,
                               const InsertStmt& stmt)
    : ctx_(ctx), table_(std::move(table)), stmt_(stmt), columns_{"inserted"}
{}

Result<void> InsertExecutor::init()
{
    inserted_count_ = 0;
    done_ = false;
    return {};
}

Result<std::optional<Tuple>> InsertExecutor::next()
{
    if (done_) {
        return std::nullopt;
    }
    done_ = true;

    // Resolve target column mapping.
    std::vector<std::size_t> col_indices;
    if (stmt_.columns.empty()) {
        col_indices.resize(table_->columns.size());
        for (std::size_t i = 0; i < table_->columns.size(); ++i) {
            col_indices[i] = i;
        }
    } else {
        std::unordered_set<std::size_t> seen;
        col_indices.reserve(stmt_.columns.size());
        for (const auto& cname : stmt_.columns) {
            auto idx = table_->find_column(cname);
            if (!idx) {
                return make_error(ErrorCode::SemanticError,
                                  "Unknown column '" + cname + "' in INSERT");
            }
            if (!seen.insert(*idx).second) {
                return make_error(ErrorCode::SemanticError,
                                  "Duplicate column '" + cname + "' in INSERT");
            }
            col_indices.push_back(*idx);
        }
    }

    for (const auto& row_exprs : stmt_.rows) {
        if (row_exprs.size() != col_indices.size()) {
            return make_error(ErrorCode::SemanticError,
                              "INSERT column count (" + std::to_string(col_indices.size()) +
                                  ") does not match VALUES count (" +
                                  std::to_string(row_exprs.size()) + ")");
        }

        Tuple tuple(table_->columns.size(), Value{std::monostate{}});
        for (std::size_t i = 0; i < row_exprs.size(); ++i) {
            auto val = evaluate_expr(*row_exprs[i], nullptr, nullptr);
            if (!val) {
                return std::unexpected(val.error());
            }
            const ColumnDef& col = table_->columns[col_indices[i]];
            auto coerced = coerce_value(*val, col.type);
            if (!coerced) {
                return make_error(ErrorCode::SemanticError,
                                  "Type mismatch for column '" + col.name + "': expected " +
                                      std::string(data_type_to_string(col.type)));
            }
            tuple[col_indices[i]] = std::move(*coerced);
        }

        // Enforce NOT NULL / PRIMARY KEY constraints.
        for (std::size_t c = 0; c < table_->columns.size(); ++c) {
            const ColumnDef& col = table_->columns[c];
            if (!col.nullable && is_null(tuple[c])) {
                return make_error(ErrorCode::ConstraintViolation,
                                  "NOT NULL constraint violated for column '" + col.name + "'");
            }
        }

        // Pre-check unique indexes before modifying heap storage.
        for (std::size_t idx_pos = 0; idx_pos < table_->indexes.size(); ++idx_pos) {
            const auto& idx_info = table_->indexes[idx_pos];
            if (!idx_info.is_unique || is_null(tuple[idx_info.column_index])) {
                continue;
            }
            auto tree = open_index_tree(ctx_, table_.get(), idx_pos);
            auto found = tree.find(tuple[idx_info.column_index]);
            if (!found) {
                return std::unexpected(found.error());
            }
            if (found->has_value()) {
                return make_error(ErrorCode::ConstraintViolation,
                                  "Duplicate key violation in unique index '" + idx_info.name +
                                      "': " + value_to_string(tuple[idx_info.column_index]));
            }
        }

        auto encoded = serialize_tuple(tuple);
        if (!encoded) {
            return std::unexpected(encoded.error());
        }

        const TxnID writer_tid = (ctx_.txn != nullptr) ? ctx_.txn->txn_id : 0;
        if (ctx_.txn_manager != nullptr && ctx_.txn != nullptr) {
            if (auto lk = ctx_.txn_manager->lock_manager().lock(
                    writer_tid, transaction::LockResource::table(table_oid(table_.get())),
                    transaction::LockMode::IX);
                !lk) {
                return std::unexpected(lk.error());
            }
        }
        const transaction::MvccHeader hdr{writer_tid, INVALID_TXN_ID, RID{},
                                          transaction::MvccHeader::FLAG_NONE};
        auto mvcc_bytes = encode_mvcc_tuple(ctx_, hdr, *encoded);
        if (!mvcc_bytes) {
            return std::unexpected(mvcc_bytes.error());
        }

        auto rid = heap_insert_tuple(ctx_, table_.get(), *mvcc_bytes);
        if (!rid) {
            return std::unexpected(rid.error());
        }

        if (ctx_.txn_manager != nullptr && ctx_.txn != nullptr) {
            if (auto lk = ctx_.txn_manager->lock_manager().lock(
                    writer_tid, transaction::LockResource::tuple(*rid),
                    transaction::LockMode::X);
                !lk) {
                return std::unexpected(lk.error());
            }
            if (auto ssi = ctx_.txn_manager->mvcc_manager().on_tuple_write(
                    writer_tid, ctx_.snapshot, table_oid(table_.get()), *rid, true);
                !ssi) {
                return std::unexpected(ssi.error());
            }
        }

        // Update all indexes on the table.
        for (std::size_t idx_pos = 0; idx_pos < table_->indexes.size(); ++idx_pos) {
            const uint32_t col_idx = table_->indexes[idx_pos].column_index;
            if (is_null(tuple[col_idx])) {
                continue;
            }
            auto tree = open_index_tree(ctx_, table_.get(), idx_pos);
            if (auto res = tree.insert(tuple[col_idx], *rid, ctx_.txn); !res) {
                if (res.error().code == ErrorCode::DuplicateKey) {
                    return make_error(ErrorCode::ConstraintViolation, res.error().message);
                }
                return std::unexpected(res.error());
            }
        }

        ++inserted_count_;
    }

    return Tuple{Value{static_cast<int64_t>(inserted_count_)}};
}

// ---- UpdateExecutor ----

UpdateExecutor::UpdateExecutor(ExecutionContext ctx, std::shared_ptr<TableInfo> table,
                               std::unique_ptr<Executor> child, const UpdateStmt& stmt)
    : ctx_(ctx), table_(std::move(table)), child_(std::move(child)), stmt_(stmt), columns_{"updated"}
{}

Result<void> UpdateExecutor::init()
{
    targets_.clear();
    updated_count_ = 0;
    done_ = false;

    if (auto res = child_->init(); !res) {
        return res;
    }
    // Materialize matching (RID, Tuple) pairs upfront to avoid the Halloween problem.
    while (true) {
        auto row = child_->next();
        if (!row) {
            return std::unexpected(row.error());
        }
        if (!row->has_value()) {
            break;
        }
        targets_.emplace_back(child_->last_rid(), std::move(**row));
    }
    return {};
}

Result<std::optional<Tuple>> UpdateExecutor::next()
{
    if (done_) {
        return std::nullopt;
    }
    done_ = true;

    std::vector<std::pair<std::size_t, const Expr*>> resolved_assignments;
    resolved_assignments.reserve(stmt_.assignments.size());
    for (const auto& a : stmt_.assignments) {
        auto idx = table_->find_column(a.column_name);
        if (!idx) {
            return make_error(ErrorCode::SemanticError,
                              "Unknown column '" + a.column_name + "' in UPDATE");
        }
        resolved_assignments.emplace_back(*idx, a.value.get());
    }

    for (const auto& [old_rid, old_tuple] : targets_) {
        Tuple new_tuple = old_tuple;
        for (const auto& [col_idx, expr] : resolved_assignments) {
            auto val = evaluate_expr(*expr, table_.get(), &old_tuple);
            if (!val) {
                return std::unexpected(val.error());
            }
            const ColumnDef& col = table_->columns[col_idx];
            auto coerced = coerce_value(*val, col.type);
            if (!coerced) {
                return make_error(ErrorCode::SemanticError,
                                  "Type mismatch for column '" + col.name + "' in UPDATE");
            }
            if (!col.nullable && is_null(*coerced)) {
                return make_error(ErrorCode::ConstraintViolation,
                                  "NOT NULL constraint violated for column '" + col.name + "'");
            }
            new_tuple[col_idx] = std::move(*coerced);
        }

        auto old_bytes_res = serialize_tuple(old_tuple);
        auto new_bytes_res = serialize_tuple(new_tuple);
        if (!old_bytes_res) return std::unexpected(old_bytes_res.error());
        if (!new_bytes_res) return std::unexpected(new_bytes_res.error());

        const TxnID writer_tid = (ctx_.txn != nullptr) ? ctx_.txn->txn_id : 0;
        transaction::MvccHeader current_hdr{0, INVALID_TXN_ID, RID{}, 0};
        std::vector<std::byte> old_raw_bytes;
        {
            auto rg = ctx_.buffer_pool->fetch_page_read(old_rid.page_id);
            if (!rg) {
                return std::unexpected(rg.error());
            }
            storage::ConstSlottedPage sp(rg->data());
            auto raw = sp.get_tuple(old_rid.slot_id);
            if (!raw) {
                return std::unexpected(raw.error());
            }
            current_hdr = transaction::MvccManager::decode_header(*raw);
            old_raw_bytes.assign(raw->begin(), raw->end());
        }

        if (ctx_.txn_manager != nullptr && ctx_.txn != nullptr) {
            if (auto cf = ctx_.txn_manager->mvcc_manager().check_write_conflict(
                    current_hdr, ctx_.snapshot, ctx_.txn->isolation_level, writer_tid);
                !cf) {
                return std::unexpected(cf.error());
            }
            if (auto lk = ctx_.txn_manager->lock_manager().lock(
                    writer_tid, transaction::LockResource::table(table_oid(table_.get())),
                    transaction::LockMode::IX);
                !lk) {
                return std::unexpected(lk.error());
            }
            if (auto lk = ctx_.txn_manager->lock_manager().lock(
                    writer_tid, transaction::LockResource::tuple(old_rid),
                    transaction::LockMode::X);
                !lk) {
                return std::unexpected(lk.error());
            }
            // Re-read the tuple after acquiring X lock in case another READ COMMITTED
            // transaction committed while we waited.
            {
                auto rg = ctx_.buffer_pool->fetch_page_read(old_rid.page_id);
                if (!rg) {
                    return std::unexpected(rg.error());
                }
                storage::ConstSlottedPage sp(rg->data());
                if (sp.is_slot_deleted(old_rid.slot_id) || sp.is_slot_forwarded(old_rid.slot_id)) {
                    continue;
                }
                auto raw = sp.get_tuple(old_rid.slot_id);
                if (!raw) {
                    return std::unexpected(raw.error());
                }
                current_hdr = transaction::MvccManager::decode_header(*raw);
                old_raw_bytes.assign(raw->begin(), raw->end());
            }
            if (auto ssi = ctx_.txn_manager->mvcc_manager().on_tuple_write(
                    writer_tid, ctx_.snapshot, table_oid(table_.get()), old_rid, false);
                !ssi) {
                return std::unexpected(ssi.error());
            }
        }

        // Preserve old version in an undo slot when updated by a different transaction.
        RID prev_ver_rid = current_hdr.prev_version_rid;
        if (ctx_.txn != nullptr && current_hdr.xmin != writer_tid) {
            transaction::MvccHeader old_ver_hdr = current_hdr;
            old_ver_hdr.xmax = writer_tid;
            auto old_ver_bytes = encode_mvcc_tuple(ctx_, old_ver_hdr, *old_bytes_res);
            if (!old_ver_bytes) {
                return std::unexpected(old_ver_bytes.error());
            }
            auto undo_rid = heap_insert_tuple(ctx_, table_.get(), *old_ver_bytes);
            if (!undo_rid) {
                return std::unexpected(undo_rid.error());
            }
            prev_ver_rid = *undo_rid;
        }

        const transaction::MvccHeader new_hdr{writer_tid, INVALID_TXN_ID, prev_ver_rid, 0};
        auto new_mvcc_bytes_res = encode_mvcc_tuple(ctx_, new_hdr, *new_bytes_res);
        if (!new_mvcc_bytes_res) {
            return std::unexpected(new_mvcc_bytes_res.error());
        }
        const auto& new_mvcc_bytes = *new_mvcc_bytes_res;

        RID new_rid = old_rid;
        bool updated_in_place = false;
        bool forwarded_old_slot = false;
        {
            auto guard = ctx_.buffer_pool->fetch_page_write(old_rid.page_id);
            if (!guard) {
                return std::unexpected(guard.error());
            }
            storage::SlottedPage sp(guard->data());
            auto upd = sp.update_tuple(old_rid.slot_id, new_mvcc_bytes);
            if (upd) {
                updated_in_place = true;
                if (ctx_.txn != nullptr && ctx_.txn_manager != nullptr) {
                    auto lsn = ctx_.txn_manager->log_update(*ctx_.txn, old_rid.page_id,
                                                            old_rid.slot_id, old_raw_bytes,
                                                            new_mvcc_bytes);
                    if (!lsn) {
                        return std::unexpected(lsn.error());
                    }
                    sp.set_lsn(*lsn);
                }
            } else if (upd.error().code != ErrorCode::OutOfMemory) {
                return std::unexpected(upd.error());
            }
        }

        if (!updated_in_place) {
            // Tuple grew past page capacity: insert on another page and forward the old slot.
            auto relocated = heap_insert_tuple(ctx_, table_.get(), new_mvcc_bytes);
            if (!relocated) {
                return std::unexpected(relocated.error());
            }
            new_rid = *relocated;

            auto guard = ctx_.buffer_pool->fetch_page_write(old_rid.page_id);
            if (!guard) {
                return std::unexpected(guard.error());
            }
            storage::SlottedPage sp(guard->data());
            if (auto fwd = sp.mark_forwarded(old_rid.slot_id, new_rid); fwd) {
                forwarded_old_slot = true;
            } else if (fwd.error().code == ErrorCode::OutOfMemory) {
                if (auto del = sp.delete_tuple(old_rid.slot_id); !del) {
                    return std::unexpected(del.error());
                }
            } else {
                return std::unexpected(fwd.error());
            }

            if (ctx_.txn != nullptr && ctx_.txn_manager != nullptr) {
                Result<LSN> lsn =
                    forwarded_old_slot
                        ? ctx_.txn_manager->log_forward(*ctx_.txn, old_rid.page_id,
                                                        old_rid.slot_id, old_raw_bytes, new_rid)
                        : ctx_.txn_manager->log_delete(*ctx_.txn, old_rid.page_id,
                                                       old_rid.slot_id, old_raw_bytes);
                if (!lsn) {
                    return std::unexpected(lsn.error());
                }
                sp.set_lsn(*lsn);
            }
        }

        // Update affected B+ Tree indexes. When old_rid is forwarded, unchanged keys
        // preserve their original RID in the index and IndexScan follows the pointer.
        for (std::size_t idx_pos = 0; idx_pos < table_->indexes.size(); ++idx_pos) {
            const uint32_t col_idx = table_->indexes[idx_pos].column_index;
            const bool key_changed = compare_keys(old_tuple[col_idx], new_tuple[col_idx]) != 0;
            const bool rid_changed = new_rid != old_rid && !forwarded_old_slot;
            if (!key_changed && !rid_changed) {
                continue;
            }
            auto tree = open_index_tree(ctx_, table_.get(), idx_pos);
            if (!is_null(old_tuple[col_idx])) {
                if (auto r = remove_index_entry(ctx_, tree, old_tuple[col_idx], old_rid); !r) {
                    return std::unexpected(r.error());
                }
            }
            if (!is_null(new_tuple[col_idx])) {
                if (auto r = tree.insert(new_tuple[col_idx], new_rid, ctx_.txn); !r) {
                    if (r.error().code == ErrorCode::DuplicateKey) {
                        return make_error(ErrorCode::ConstraintViolation, r.error().message);
                    }
                    return std::unexpected(r.error());
                }
            }
        }

        ++updated_count_;
    }

    return Tuple{Value{static_cast<int64_t>(updated_count_)}};
}

// ---- DeleteExecutor ----

DeleteExecutor::DeleteExecutor(ExecutionContext ctx, std::shared_ptr<TableInfo> table,
                               std::unique_ptr<Executor> child)
    : ctx_(ctx), table_(std::move(table)), child_(std::move(child)), columns_{"deleted"}
{}

Result<void> DeleteExecutor::init()
{
    targets_.clear();
    deleted_count_ = 0;
    done_ = false;

    if (auto res = child_->init(); !res) {
        return res;
    }
    while (true) {
        auto row = child_->next();
        if (!row) {
            return std::unexpected(row.error());
        }
        if (!row->has_value()) {
            break;
        }
        targets_.emplace_back(child_->last_rid(), std::move(**row));
    }
    return {};
}

Result<std::optional<Tuple>> DeleteExecutor::next()
{
    if (done_) {
        return std::nullopt;
    }
    done_ = true;

    for (const auto& [rid, tuple] : targets_) {
        const TxnID writer_tid = (ctx_.txn != nullptr) ? ctx_.txn->txn_id : 0;
        transaction::MvccHeader current_hdr{0, INVALID_TXN_ID, RID{}, 0};
        std::vector<std::byte> old_raw_bytes;
        {
            auto rg = ctx_.buffer_pool->fetch_page_read(rid.page_id);
            if (!rg) {
                return std::unexpected(rg.error());
            }
            storage::ConstSlottedPage sp(rg->data());
            auto raw = sp.get_tuple(rid.slot_id);
            if (!raw) {
                return std::unexpected(raw.error());
            }
            current_hdr = transaction::MvccManager::decode_header(*raw);
            old_raw_bytes.assign(raw->begin(), raw->end());
        }

        if (ctx_.txn_manager != nullptr && ctx_.txn != nullptr) {
            if (auto cf = ctx_.txn_manager->mvcc_manager().check_write_conflict(
                    current_hdr, ctx_.snapshot, ctx_.txn->isolation_level, writer_tid);
                !cf) {
                return std::unexpected(cf.error());
            }
            if (auto lk = ctx_.txn_manager->lock_manager().lock(
                    writer_tid, transaction::LockResource::table(table_oid(table_.get())),
                    transaction::LockMode::IX);
                !lk) {
                return std::unexpected(lk.error());
            }
            if (auto lk = ctx_.txn_manager->lock_manager().lock(
                    writer_tid, transaction::LockResource::tuple(rid), transaction::LockMode::X);
                !lk) {
                return std::unexpected(lk.error());
            }
            // Re-read the tuple after acquiring X lock in case another READ COMMITTED
            // transaction committed while we waited.
            {
                auto rg = ctx_.buffer_pool->fetch_page_read(rid.page_id);
                if (!rg) {
                    return std::unexpected(rg.error());
                }
                storage::ConstSlottedPage sp(rg->data());
                if (sp.is_slot_deleted(rid.slot_id) || sp.is_slot_forwarded(rid.slot_id)) {
                    continue;
                }
                auto raw = sp.get_tuple(rid.slot_id);
                if (!raw) {
                    return std::unexpected(raw.error());
                }
                current_hdr = transaction::MvccManager::decode_header(*raw);
                old_raw_bytes.assign(raw->begin(), raw->end());
            }
            if (auto ssi = ctx_.txn_manager->mvcc_manager().on_tuple_write(
                    writer_tid, ctx_.snapshot, table_oid(table_.get()), rid, false);
                !ssi) {
                return std::unexpected(ssi.error());
            }
        }

        // Remove from indexes: for non-unique indexes under active concurrent MVCC
        // snapshots, defer physical index removal to VACUUM so older snapshots still
        // see the logically deleted row via IndexScan. Unique indexes must remove
        // immediately so subsequent INSERTs of the same key succeed.
        const bool has_older_active_snapshot =
            ctx_.txn != nullptr && ctx_.txn_manager != nullptr &&
            ctx_.txn_manager->mvcc_manager().oldest_active_xmin(
                ctx_.txn_manager->next_txn_id()) < writer_tid;
        for (std::size_t idx_pos = 0; idx_pos < table_->indexes.size(); ++idx_pos) {
            if (has_older_active_snapshot && !table_->indexes[idx_pos].is_unique) {
                continue;
            }
            const uint32_t col_idx = table_->indexes[idx_pos].column_index;
            if (is_null(tuple[col_idx])) {
                continue;
            }
            auto tree = open_index_tree(ctx_, table_.get(), idx_pos);
            if (auto r = remove_index_entry(ctx_, tree, tuple[col_idx], rid); !r) {
                return std::unexpected(r.error());
            }
        }

        auto old_bytes = serialize_tuple(tuple);
        if (!old_bytes) {
            return std::unexpected(old_bytes.error());
        }

        auto guard = ctx_.buffer_pool->fetch_page_write(rid.page_id);
        if (!guard) {
            return std::unexpected(guard.error());
        }
        storage::SlottedPage sp(guard->data());
        if (ctx_.txn != nullptr && ctx_.txn_manager != nullptr) {
            // Mark xmax = writer_tid in-place on the existing tuple bytes (preserving
            // any overflow stub without re-allocating overflow pages).
            current_hdr.xmax = writer_tid;
            std::vector<std::byte> deleted_mvcc = old_raw_bytes;
            if (transaction::MvccManager::has_mvcc_header(deleted_mvcc)) {
                transaction::MvccManager::write_header_in_place(deleted_mvcc, current_hdr);
            } else {
                auto encoded_del = encode_mvcc_tuple(ctx_, current_hdr, *old_bytes);
                if (!encoded_del) {
                    return std::unexpected(encoded_del.error());
                }
                deleted_mvcc = std::move(*encoded_del);
            }
            if (auto upd = sp.update_tuple(rid.slot_id, deleted_mvcc); !upd) {
                return std::unexpected(upd.error());
            }
            auto lsn = ctx_.txn_manager->log_update(*ctx_.txn, rid.page_id, rid.slot_id,
                                                    old_raw_bytes, deleted_mvcc);
            if (!lsn) {
                return std::unexpected(lsn.error());
            }
            sp.set_lsn(*lsn);
        } else {
            if (auto del = sp.delete_tuple(rid.slot_id); !del) {
                return std::unexpected(del.error());
            }
        }
        ++deleted_count_;
    }

    return Tuple{Value{static_cast<int64_t>(deleted_count_)}};
}

// ---- QueryEngine ----

QueryEngine::QueryEngine(storage::BufferPool* buffer_pool, Catalog* catalog,
                         transaction::TransactionManager* txn_manager)
    : buffer_pool_(buffer_pool), catalog_(catalog), txn_manager_(txn_manager)
{}

std::unique_ptr<Executor> QueryEngine::build_scan_executor(
    ExecutionContext ctx, std::shared_ptr<const TableInfo> table, const Expr* where_clause,
    bool& used_index)
{
    used_index = false;
    std::unique_ptr<Executor> scan;

    if (auto plan = extract_index_plan(table.get(), where_clause); plan.has_value()) {
        used_index = true;
        scan = std::make_unique<IndexScanExecutor>(ctx, table, std::move(plan->index),
                                                   std::move(plan->low), std::move(plan->high),
                                                   plan->low_inclusive, plan->high_inclusive);
    } else {
        scan = std::make_unique<SeqScanExecutor>(ctx, table);
    }

    if (where_clause != nullptr) {
        return std::make_unique<FilterExecutor>(std::move(scan), std::move(table), where_clause);
    }
    return scan;
}

Result<QueryResult> QueryEngine::execute_statement(const Statement& stmt,
                                                   transaction::Transaction* txn)
{
    if (const auto* s = std::get_if<CreateTableStmt>(&stmt)) {
        return exec_create_table(*s, txn);
    }
    if (const auto* s = std::get_if<DropTableStmt>(&stmt)) {
        return exec_drop_table(*s, txn);
    }
    if (const auto* s = std::get_if<CreateIndexStmt>(&stmt)) {
        return exec_create_index(*s, txn);
    }
    if (const auto* s = std::get_if<InsertStmt>(&stmt)) {
        return exec_insert(*s, txn);
    }
    if (const auto* s = std::get_if<SelectStmt>(&stmt)) {
        return exec_select(*s, txn);
    }
    if (const auto* s = std::get_if<UpdateStmt>(&stmt)) {
        return exec_update(*s, txn);
    }
    if (const auto* s = std::get_if<DeleteStmt>(&stmt)) {
        return exec_delete(*s, txn);
    }
    if (const auto* s = std::get_if<VacuumStmt>(&stmt)) {
        return exec_vacuum(*s);
    }
    return make_error(ErrorCode::InvalidArgument,
                      "Transaction control statements must be handled by Database");
}

Result<std::string> QueryEngine::explain_statement(const Statement& stmt) const
{
    auto format_scan = [&](const TableInfo* table, const Expr* where_clause) -> std::string {
        std::string out;
        if (auto plan = extract_index_plan(table, where_clause); plan.has_value()) {
            out += "IndexScan(" + table->name + " via " + plan->index.name + " on " +
                   plan->index.column_name;
            if (plan->low.has_value() || plan->high.has_value()) {
                out += ", range=";
                out += plan->low_inclusive ? "[" : "(";
                out += plan->low.has_value() ? value_to_string(*plan->low) : "-inf";
                out += ", ";
                out += plan->high.has_value() ? value_to_string(*plan->high) : "+inf";
                out += plan->high_inclusive ? "]" : ")";
            }
            out += ")";
        } else {
            out += "SeqScan(" + table->name + ")";
        }
        if (where_clause != nullptr) {
            out = "Filter -> " + out;
        }
        return out;
    };

    if (const auto* s = std::get_if<SelectStmt>(&stmt)) {
        auto table = catalog_->get_table(s->table_name);
        if (table == nullptr) {
            return make_error(ErrorCode::SemanticError, "Table not found: " + s->table_name);
        }
        std::string plan = format_scan(table.get(), s->where_clause.get());
        if (!s->order_by.empty()) {
            plan = "Sort -> " + plan;
        }
        if (s->limit.has_value()) {
            plan = "Limit(" + std::to_string(*s->limit) + ") -> " + plan;
        }
        return "Project -> " + plan;
    }
    if (const auto* s = std::get_if<UpdateStmt>(&stmt)) {
        auto table = catalog_->get_table(s->table_name);
        if (table == nullptr) {
            return make_error(ErrorCode::SemanticError, "Table not found: " + s->table_name);
        }
        return "Update(" + s->table_name + ") -> " + format_scan(table.get(), s->where_clause.get());
    }
    if (const auto* s = std::get_if<DeleteStmt>(&stmt)) {
        auto table = catalog_->get_table(s->table_name);
        if (table == nullptr) {
            return make_error(ErrorCode::SemanticError, "Table not found: " + s->table_name);
        }
        return "Delete(" + s->table_name + ") -> " + format_scan(table.get(), s->where_clause.get());
    }
    if (const auto* s = std::get_if<InsertStmt>(&stmt)) {
        return "Insert(" + s->table_name + ", rows=" + std::to_string(s->rows.size()) + ")";
    }
    if (const auto* s = std::get_if<CreateTableStmt>(&stmt)) {
        return "DDL CreateTable(" + s->table_name + ")";
    }
    if (const auto* s = std::get_if<DropTableStmt>(&stmt)) {
        return "DDL DropTable(" + s->table_name + ")";
    }
    if (const auto* s = std::get_if<CreateIndexStmt>(&stmt)) {
        return "DDL CreateIndex(" + s->index_name + " on " + s->table_name + "." +
               s->column_name + ")";
    }
    if (std::holds_alternative<BeginStmt>(stmt)) {
        return "TCL BeginTransaction";
    }
    if (std::holds_alternative<CommitStmt>(stmt)) {
        return "TCL CommitTransaction";
    }
    if (std::holds_alternative<RollbackStmt>(stmt)) {
        return "TCL RollbackTransaction";
    }
    return make_error(ErrorCode::InvalidArgument, "Unsupported statement in EXPLAIN");
}

Result<QueryResult> QueryEngine::exec_create_table(const CreateTableStmt& stmt,
                                                   transaction::Transaction* txn)
{
    if (catalog_->get_table(stmt.table_name) != nullptr) {
        if (stmt.if_not_exists) {
            QueryResult res{};
            res.message = "Table '" + stmt.table_name + "' already exists";
            return res;
        }
        return make_error(ErrorCode::SemanticError,
                          "Table already exists: " + stmt.table_name);
    }

    std::unordered_set<std::string> seen_cols;
    std::optional<std::size_t> pk_col_idx;
    for (std::size_t i = 0; i < stmt.columns.size(); ++i) {
        const std::string lower = to_lower_ascii(stmt.columns[i].name);
        if (!seen_cols.insert(lower).second) {
            return make_error(ErrorCode::SemanticError,
                              "Duplicate column name: " + stmt.columns[i].name);
        }
        if (stmt.columns[i].primary_key) {
            if (pk_col_idx.has_value()) {
                return make_error(ErrorCode::SemanticError,
                                  "Only a single PRIMARY KEY column is supported");
            }
            pk_col_idx = i;
        }
    }

    TableInfo info{};
    info.name = stmt.table_name;
    info.columns = stmt.columns;

    // Automatically create a unique B+ Tree index for PRIMARY KEY column.
    if (pk_col_idx.has_value()) {
        const ColumnDef& pk_col = info.columns[*pk_col_idx];
        auto tree = index::BPlusTree::create(buffer_pool_, pk_col.type, /*unique=*/true,
                                             txn_manager_, txn);
        if (!tree) {
            return std::unexpected(tree.error());
        }
        info.indexes.push_back(IndexInfo{
            "__pk_" + info.name,
            info.name,
            pk_col.name,
            static_cast<uint32_t>(*pk_col_idx),
            pk_col.type,
            tree->root_page_id(),
            true,
        });
    }

    auto created = catalog_->create_table(std::move(info), txn);
    if (!created) {
        return std::unexpected(created.error());
    }

    QueryResult res{};
    res.message = "Created table '" + stmt.table_name + "'";
    return res;
}

Result<QueryResult> QueryEngine::exec_drop_table(const DropTableStmt& stmt,
                                                 transaction::Transaction* txn)
{
    auto table = catalog_->get_table(stmt.table_name);
    if (table == nullptr) {
        if (stmt.if_exists) {
            QueryResult res{};
            res.message = "Table '" + stmt.table_name + "' does not exist";
            return res;
        }
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + stmt.table_name);
    }

    // Collect all heap, overflow, and B+ Tree index pages for space reclamation.
    std::vector<PageID> pages_to_reclaim;
    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn);
    PageID heap_pid = table->first_heap_page_id;
    std::unordered_set<PageID> visited_heap;
    while (heap_pid != INVALID_PAGE_ID && visited_heap.insert(heap_pid).second) {
        pages_to_reclaim.push_back(heap_pid);
        auto hg = buffer_pool_->fetch_page_read(heap_pid);
        if (!hg) {
            break;
        }
        storage::ConstSlottedPage sp(hg->data());
        const uint16_t slots = sp.slot_count();
        for (SlotID sid = 0; sid < slots; ++sid) {
            if (sp.is_slot_deleted(sid) || sp.is_slot_forwarded(sid)) {
                continue;
            }
            if (auto raw = sp.get_tuple(sid); raw.has_value()) {
                collect_overflow_pages(ctx, *raw, pages_to_reclaim);
            }
        }
        heap_pid = sp.next_page_id();
    }
    for (std::size_t idx_pos = 0; idx_pos < table->indexes.size(); ++idx_pos) {
        auto tree = open_index_tree(ctx, table.get(), idx_pos);
        if (auto idx_pages = tree.collect_all_pages(); idx_pages.has_value()) {
            pages_to_reclaim.insert(pages_to_reclaim.end(), idx_pages->begin(), idx_pages->end());
        }
    }

    if (auto res = catalog_->drop_table(stmt.table_name, txn); !res) {
        return std::unexpected(res.error());
    }

    if (!pages_to_reclaim.empty()) {
        if (txn != nullptr) {
            txn->pending_free_pages.insert(txn->pending_free_pages.end(),
                                           pages_to_reclaim.begin(), pages_to_reclaim.end());
        } else {
            buffer_pool_->reclaim_pages(pages_to_reclaim);
            (void)catalog_->save(nullptr);
        }
    }

    QueryResult res{};
    res.message = "Dropped table '" + stmt.table_name + "'";
    return res;
}

Result<QueryResult> QueryEngine::exec_create_index(const CreateIndexStmt& stmt,
                                                   transaction::Transaction* txn)
{
    auto table = catalog_->get_table(stmt.table_name);
    if (table == nullptr) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + stmt.table_name);
    }
    if (catalog_->index_exists(stmt.index_name)) {
        return make_error(ErrorCode::SemanticError,
                          "Index already exists: " + stmt.index_name);
    }
    auto col_idx = table->find_column(stmt.column_name);
    if (!col_idx) {
        return make_error(ErrorCode::SemanticError,
                          "Column '" + stmt.column_name + "' does not exist in table '" +
                              stmt.table_name + "'");
    }

    const ColumnDef& col = table->columns[*col_idx];
    auto tree_res = index::BPlusTree::create(buffer_pool_, col.type, stmt.unique,
                                             txn_manager_, txn);
    if (!tree_res) {
        return std::unexpected(tree_res.error());
    }
    index::BPlusTree tree = std::move(*tree_res);

    // Backfill all existing live tuples into the newly created B+ Tree index.
    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn);
    SeqScanExecutor scan(ctx, table);
    if (auto r = scan.init(); !r) {
        return std::unexpected(r.error());
    }
    while (true) {
        auto row = scan.next();
        if (!row) {
            return std::unexpected(row.error());
        }
        if (!row->has_value()) {
            break;
        }
        const Value& key = (**row)[*col_idx];
        if (is_null(key)) {
            continue;
        }
        if (auto ins = tree.insert(key, scan.last_rid(), txn); !ins) {
            if (ins.error().code == ErrorCode::DuplicateKey) {
                return make_error(ErrorCode::ConstraintViolation, ins.error().message);
            }
            return std::unexpected(ins.error());
        }
    }

    IndexInfo info{
        stmt.index_name,
        table->name,
        col.name,
        static_cast<uint32_t>(*col_idx),
        col.type,
        tree.root_page_id(),
        stmt.unique,
    };
    if (auto added = catalog_->add_index(table->name, std::move(info), txn); !added) {
        return std::unexpected(added.error());
    }

    QueryResult res{};
    res.message = "Created index '" + stmt.index_name + "' on " + table->name + "(" + col.name + ")";
    return res;
}

Result<QueryResult> QueryEngine::exec_insert(const InsertStmt& stmt,
                                             transaction::Transaction* txn)
{
    auto table = catalog_->get_table(stmt.table_name);
    if (table == nullptr) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + stmt.table_name);
    }

    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn);
    InsertExecutor exec(ctx, table, stmt);
    if (auto r = exec.init(); !r) {
        return std::unexpected(r.error());
    }
    auto out = exec.next();
    if (!out) {
        return std::unexpected(out.error());
    }

    QueryResult res{};
    res.affected_rows = exec.affected_rows();
    res.message = "Inserted " + std::to_string(res.affected_rows) + " row(s)";
    return res;
}

Result<QueryResult> QueryEngine::exec_select(const SelectStmt& stmt,
                                             transaction::Transaction* txn)
{
    auto table = catalog_->get_table(stmt.table_name);
    if (table == nullptr) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + stmt.table_name);
    }

    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn);
    bool used_index = false;
    std::unique_ptr<Executor> plan =
        build_scan_executor(ctx, table, stmt.where_clause.get(), used_index);

    // Apply ORDER BY before projection so ORDER BY can reference any table column.
    if (!stmt.order_by.empty()) {
        plan = std::make_unique<SortExecutor>(std::move(plan), table, stmt.order_by);
    }

    plan = std::make_unique<ProjectExecutor>(std::move(plan), table, stmt.select_list);

    if (stmt.limit.has_value()) {
        plan = std::make_unique<LimitExecutor>(std::move(plan), *stmt.limit);
    }

    if (auto r = plan->init(); !r) {
        return std::unexpected(r.error());
    }

    QueryResult res{};
    res.columns = plan->output_columns();
    res.used_index = used_index;

    while (true) {
        auto row = plan->next();
        if (!row) {
            return std::unexpected(row.error());
        }
        if (!row->has_value()) {
            break;
        }
        res.rows.push_back(std::move(**row));
    }
    res.affected_rows = res.rows.size();
    return res;
}

Result<QueryResult> QueryEngine::exec_update(const UpdateStmt& stmt,
                                             transaction::Transaction* txn)
{
    auto table = catalog_->get_table(stmt.table_name);
    if (table == nullptr) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + stmt.table_name);
    }

    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn);
    bool used_index = false;
    auto scan = build_scan_executor(ctx, table, stmt.where_clause.get(), used_index);
    UpdateExecutor exec(ctx, table, std::move(scan), stmt);

    if (auto r = exec.init(); !r) {
        return std::unexpected(r.error());
    }
    auto out = exec.next();
    if (!out) {
        return std::unexpected(out.error());
    }

    QueryResult res{};
    res.affected_rows = exec.affected_rows();
    res.used_index = used_index;
    res.message = "Updated " + std::to_string(res.affected_rows) + " row(s)";
    return res;
}

Result<QueryResult> QueryEngine::exec_delete(const DeleteStmt& stmt,
                                             transaction::Transaction* txn)
{
    auto table = catalog_->get_table(stmt.table_name);
    if (table == nullptr) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + stmt.table_name);
    }

    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn);
    bool used_index = false;
    auto scan = build_scan_executor(ctx, table, stmt.where_clause.get(), used_index);
    DeleteExecutor exec(ctx, table, std::move(scan));

    if (auto r = exec.init(); !r) {
        return std::unexpected(r.error());
    }
    auto out = exec.next();
    if (!out) {
        return std::unexpected(out.error());
    }

    QueryResult res{};
    res.affected_rows = exec.affected_rows();
    res.used_index = used_index;
    res.message = "Deleted " + std::to_string(res.affected_rows) + " row(s)";
    return res;
}

Result<QueryResult> QueryEngine::exec_vacuum(const VacuumStmt& stmt)
{
    std::vector<std::string> target_tables;
    if (stmt.table_name.has_value()) {
        if (catalog_->get_table(*stmt.table_name) == nullptr) {
            return make_error(ErrorCode::SemanticError,
                              "Table does not exist: " + *stmt.table_name);
        }
        target_tables.push_back(*stmt.table_name);
    } else {
        target_tables = catalog_->list_tables();
    }

    const TxnID oldest_active =
        (txn_manager_ != nullptr)
            ? txn_manager_->mvcc_manager().oldest_active_xmin(txn_manager_->next_txn_id())
            : 1;

    transaction::Transaction* vac_txn = nullptr;
    if (txn_manager_ != nullptr) {
        auto t = txn_manager_->begin(transaction::IsolationLevel::READ_COMMITTED);
        if (!t) {
            return std::unexpected(t.error());
        }
        vac_txn = *t;
    }

    auto abort_vac_if_needed = [&]() {
        if (vac_txn != nullptr && txn_manager_ != nullptr) {
            (void)txn_manager_->abort(*vac_txn);
            vac_txn = nullptr;
        }
    };

    ExecutionContext vac_ctx{buffer_pool_, catalog_, txn_manager_, vac_txn, {}};
    uint64_t reclaimed = 0;
    for (const auto& tname : target_tables) {
        auto table = catalog_->get_table(tname);
        if (table == nullptr) {
            continue;
        }

        PageID pid = table->first_heap_page_id;
        while (pid != INVALID_PAGE_ID) {
            auto guard = buffer_pool_->fetch_page_write(pid);
            if (!guard) {
                abort_vac_if_needed();
                return std::unexpected(guard.error());
            }
            std::array<std::byte, PAGE_SIZE> before_image{};
            if (vac_txn != nullptr) {
                std::memcpy(before_image.data(), guard->const_data().data(), PAGE_SIZE);
            }
            storage::SlottedPage sp(guard->data());
            const uint16_t count = sp.slot_count();
            bool modified_page = false;

            for (SlotID sid = 0; sid < count; ++sid) {
                if (sp.is_slot_deleted(sid) || sp.is_slot_forwarded(sid)) {
                    continue;
                }
                auto raw = sp.get_tuple(sid);
                if (!raw) {
                    continue;
                }
                const auto hdr = transaction::MvccManager::decode_header(*raw);
                if (txn_manager_ != nullptr &&
                    txn_manager_->mvcc_manager().is_dead(hdr, oldest_active)) {
                    if (vac_txn != nullptr) {
                        collect_overflow_pages(vac_ctx, *raw, vac_txn->pending_free_pages);
                    }
                    // Best-effort index cleanup for any dead version.
                    if (auto tup = decode_mvcc_tuple(vac_ctx, *raw); tup.has_value()) {
                        for (std::size_t idx_pos = 0; idx_pos < table->indexes.size(); ++idx_pos) {
                            const uint32_t col_idx = table->indexes[idx_pos].column_index;
                            if (col_idx < tup->size() && !is_null((*tup)[col_idx])) {
                                auto tree = open_index_tree(vac_ctx, table.get(), idx_pos);
                                (void)tree.remove((*tup)[col_idx], RID{pid, sid}, vac_txn);
                            }
                        }
                    }
                    if (auto del = sp.delete_tuple(sid); del.has_value()) {
                        modified_page = true;
                        ++reclaimed;
                    }
                }
            }
            if (modified_page) {
                (void)sp.compact();
                if (vac_txn != nullptr && txn_manager_ != nullptr) {
                    auto lsn = txn_manager_->log_page_write(*vac_txn, pid, before_image,
                                                            guard->const_data());
                    if (!lsn) {
                        abort_vac_if_needed();
                        return std::unexpected(lsn.error());
                    }
                    sp.set_lsn(*lsn);
                }
            }
            pid = sp.next_page_id();
        }
    }

    if (vac_txn != nullptr && txn_manager_ != nullptr) {
        if (auto c = txn_manager_->commit(*vac_txn); !c) {
            return std::unexpected(c.error());
        }
        vac_txn = nullptr;
    }

    if (txn_manager_ != nullptr) {
        txn_manager_->mvcc_manager().prune_history(oldest_active);
    }

    QueryResult res{};
    res.affected_rows = reclaimed;
    res.message = "VACUUM complete (reclaimed " + std::to_string(reclaimed) + " dead tuple(s))";
    return res;
}

bool checked_add(int64_t a, int64_t b, int64_t& out) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_add_overflow(a, b, &out);
#else
    if ((b > 0 && a > std::numeric_limits<int64_t>::max() - b) ||
        (b < 0 && a < std::numeric_limits<int64_t>::min() - b)) {
        return true;
    }
    out = a + b;
    return false;
#endif
}

bool checked_sub(int64_t a, int64_t b, int64_t& out) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_sub_overflow(a, b, &out);
#else
    if ((b < 0 && a > std::numeric_limits<int64_t>::max() + b) ||
        (b > 0 && a < std::numeric_limits<int64_t>::min() + b)) {
        return true;
    }
    out = a - b;
    return false;
#endif
}

bool checked_mul(int64_t a, int64_t b, int64_t& out) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_mul_overflow(a, b, &out);
#else
    if (a > 0) {
        if (b > 0) {
            if (a > std::numeric_limits<int64_t>::max() / b) {
                return true;
            }
        } else {
            if (b < std::numeric_limits<int64_t>::min() / a) {
                return true;
            }
        }
    } else {
        if (b > 0) {
            if (a < std::numeric_limits<int64_t>::min() / b) {
                return true;
            }
        } else if (a != 0) {
            if (b < std::numeric_limits<int64_t>::max() / a) {
                return true;
            }
        }
    }
    out = a * b;
    return false;
#endif
}

} // namespace tinydb::query
