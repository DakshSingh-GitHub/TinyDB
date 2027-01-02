#include "tdb/query/executor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <queue>
#include <random>
#include <unordered_map>
#include <unordered_set>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "tdb/common/auth.hpp"
#include "tdb/common/serializer.hpp"
#include "tdb/index/fts_index.hpp"
#include "tdb/query/optimizer.hpp"
#include "tdb/query/vectorized.hpp"
#include "tdb/query/parser.hpp"
#include "tdb/storage/slotted_page.hpp"
#include "tdb/transaction/lock_manager.hpp"
#include "tdb/transaction/mvcc.hpp"

namespace tdb::query {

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

Result<void> decode_mvcc_tuple_into(ExecutionContext ctx, std::span<const std::byte> raw,
                                    Tuple& out)
{
    const auto hdr = transaction::MvccManager::decode_header(raw);
    const auto inline_payload = transaction::MvccManager::decode_payload(raw);
    if ((hdr.flags & transaction::MvccHeader::FLAG_OVERFLOW) == 0U) {
        return deserialize_tuple_into(inline_payload, out);
    }
    auto t = decode_mvcc_tuple(ctx, raw);
    if (!t) {
        return std::unexpected(t.error());
    }
    out = std::move(*t);
    return {};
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
                                             transaction::Transaction* txn,
                                             const std::vector<Value>* params = nullptr,
                                             const SubqueryEvaluator* subquery_eval = nullptr,
                                             std::size_t work_mem_bytes = 4 * 1024 * 1024,
                                             std::filesystem::path temp_dir = {})
{
    ExecutionContext ctx{bp, cat, tm, txn, {}, params, subquery_eval, nullptr, nullptr,
                         work_mem_bytes, std::move(temp_dir)};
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

// Order-preserving binary key encoding for multi-column composite B+ Tree indexes.
BlobValue encode_composite_key(std::span<const Value> vals)
{
    BlobValue out;
    out.data.reserve(vals.size() * 12);
    auto append_u64_be = [&](uint64_t v) {
        for (int i = 7; i >= 0; --i) {
            out.data.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
        }
    };
    auto append_u32_be = [&](uint32_t v) {
        for (int i = 3; i >= 0; --i) {
            out.data.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
        }
    };
    for (const auto& v : vals) {
        const DataType dt = value_type(v);
        out.data.push_back(static_cast<uint8_t>(dt));
        switch (dt) {
        case DataType::NULL_TYPE:
            break;
        case DataType::INT64: {
            const uint64_t u = static_cast<uint64_t>(std::get<int64_t>(v)) ^ (1ULL << 63U);
            append_u64_be(u);
            break;
        }
        case DataType::DOUBLE: {
            uint64_t bits = 0;
            double d = std::get<double>(v);
            std::memcpy(&bits, &d, sizeof(bits));
            bits = (bits & (1ULL << 63U)) ? ~bits : (bits ^ (1ULL << 63U));
            append_u64_be(bits);
            break;
        }
        case DataType::VARCHAR: {
            for (char c : std::get<std::string>(v)) {
                auto b = static_cast<uint8_t>(c);
                if (b == 0x00U) {
                    out.data.push_back(0x00U);
                    out.data.push_back(0xFFU);
                } else {
                    out.data.push_back(b);
                }
            }
            out.data.push_back(0x00U);
            out.data.push_back(0x00U);
            break;
        }
        case DataType::BOOL:
            out.data.push_back(std::get<bool>(v) ? 1U : 0U);
            break;
        case DataType::BLOB: {
            for (uint8_t b : std::get<BlobValue>(v).data) {
                if (b == 0x00U) {
                    out.data.push_back(0x00U);
                    out.data.push_back(0xFFU);
                } else {
                    out.data.push_back(b);
                }
            }
            out.data.push_back(0x00U);
            out.data.push_back(0x00U);
            break;
        }
        case DataType::TIMESTAMP: {
            const uint64_t u =
                static_cast<uint64_t>(std::get<TimestampValue>(v).micros_since_epoch) ^
                (1ULL << 63U);
            append_u64_be(u);
            break;
        }
        case DataType::DATE: {
            const uint32_t u =
                static_cast<uint32_t>(std::get<DateValue>(v).days_since_epoch) ^ (1U << 31U);
            append_u32_be(u);
            break;
        }
        case DataType::JSON: {
            for (char c : std::get<JsonValue>(v).json) {
                auto b = static_cast<uint8_t>(c);
                if (b == 0x00U) {
                    out.data.push_back(0x00U);
                    out.data.push_back(0xFFU);
                } else {
                    out.data.push_back(b);
                }
            }
            out.data.push_back(0x00U);
            out.data.push_back(0x00U);
            break;
        }
        case DataType::NUMERIC: {
            const auto& nv = std::get<NumericValue>(v);
            append_u64_be(static_cast<uint64_t>(nv.hi) ^ (1ULL << 63U));
            append_u64_be(nv.lo);
            out.data.push_back(nv.scale);
            break;
        }
        case DataType::UUID: {
            const auto& uv = std::get<UuidValue>(v);
            out.data.insert(out.data.end(), uv.bytes.begin(), uv.bytes.end());
            break;
        }
        }
    }
    return out;
}

std::optional<Value> extract_index_key(const IndexInfo& idx, const Tuple& tuple)
{
    if (idx.is_composite()) {
        std::vector<Value> parts;
        parts.reserve(idx.column_indices.size());
        for (uint32_t ci : idx.column_indices) {
            if (ci >= tuple.size() || is_null(tuple[ci])) {
                return std::nullopt;
            }
            parts.push_back(tuple[ci]);
        }
        return Value{encode_composite_key(parts)};
    }
    if (idx.column_index >= tuple.size() || is_null(tuple[idx.column_index])) {
        return std::nullopt;
    }
    return tuple[idx.column_index];
}

void pad_tuple_to_schema(Tuple& tuple, const TableInfo& table)
{
    if (tuple.size() < table.columns.size()) {
        const std::size_t old_sz = tuple.size();
        tuple.resize(table.columns.size(), Value{std::monostate{}});
        for (std::size_t i = old_sz; i < table.columns.size(); ++i) {
            if (table.columns[i].default_value.has_value()) {
                tuple[i] = *table.columns[i].default_value;
            }
        }
    }
}

Result<void> validate_check_constraints(const TableInfo& table, const Tuple& tuple)
{
    for (const auto& chk_sql : table.check_constraints) {
        auto parsed = Parser::parse_single("SELECT " + chk_sql);
        if (!parsed) {
            return make_error(ErrorCode::ConstraintViolation,
                              "Invalid CHECK constraint '" + chk_sql + "'");
        }
        const auto* sel = std::get_if<SelectStmt>(&*parsed);
        if (sel == nullptr || sel->select_list.empty() || sel->select_list[0].expr == nullptr) {
            return make_error(ErrorCode::ConstraintViolation,
                              "Invalid CHECK constraint expression");
        }
        auto val = evaluate_expr(*sel->select_list[0].expr, &table, &tuple);
        if (!val) {
            return std::unexpected(val.error());
        }
        if (const auto* b = std::get_if<bool>(&*val); b != nullptr && !*b) {
            return make_error(ErrorCode::ConstraintViolation,
                              "CHECK constraint violated: (" + chk_sql + ")");
        }
    }
    return {};
}

Result<void> validate_foreign_keys_on_write(ExecutionContext ctx, const TableInfo& table,
                                            const Tuple& tuple)
{
    if (ctx.catalog == nullptr || table.foreign_keys.empty()) {
        return {};
    }
    for (const auto& fk : table.foreign_keys) {
        std::vector<Value> fk_vals;
        fk_vals.reserve(fk.columns.size());
        bool any_null = false;
        for (const auto& cname : fk.columns) {
            auto ci = table.find_column(cname);
            if (!ci || *ci >= tuple.size()) {
                return make_error(ErrorCode::SemanticError,
                                  "Foreign key column not found: " + cname);
            }
            if (is_null(tuple[*ci])) {
                any_null = true;
                break;
            }
            fk_vals.push_back(tuple[*ci]);
        }
        if (any_null) {
            continue; // SQL MATCH SIMPLE: NULL skips FK check
        }

        auto ref_table = ctx.catalog->get_table(fk.ref_table);
        if (ref_table == nullptr) {
            return make_error(ErrorCode::ConstraintViolation,
                              "Referenced table does not exist: " + fk.ref_table);
        }
        std::vector<std::size_t> ref_indices;
        if (fk.ref_columns.empty()) {
            for (std::size_t i = 0; i < ref_table->columns.size(); ++i) {
                if (ref_table->columns[i].primary_key) {
                    ref_indices.push_back(i);
                }
            }
        } else {
            for (const auto& rc : fk.ref_columns) {
                auto ri = ref_table->find_column(rc);
                if (!ri) {
                    return make_error(ErrorCode::ConstraintViolation,
                                      "Referenced column not found: " + fk.ref_table + "." + rc);
                }
                ref_indices.push_back(*ri);
            }
        }
        if (ref_indices.size() != fk_vals.size()) {
            return make_error(ErrorCode::ConstraintViolation,
                              "Foreign key column count mismatch with referenced table '" +
                                  fk.ref_table + "'");
        }

        // Fast path: single-column indexed lookup on referenced table.
        bool found_match = false;
        if (ref_indices.size() == 1) {
            if (const IndexInfo* ridx = ref_table->find_index_for_column(ref_indices[0]);
                ridx != nullptr && !ridx->is_composite()) {
                auto coerced = coerce_value(fk_vals[0], ridx->key_type);
                if (coerced.has_value()) {
                    IndexScanExecutor iscan(ctx, ref_table, *ridx, *coerced, *coerced, true, true);
                    if (auto r = iscan.init(); !r) return std::unexpected(r.error());
                    auto row = iscan.next();
                    if (!row) return std::unexpected(row.error());
                    found_match = row->has_value();
                }
            } else {
                SeqScanExecutor scan(ctx, ref_table);
                if (auto r = scan.init(); !r) return std::unexpected(r.error());
                while (true) {
                    auto row = scan.next();
                    if (!row) return std::unexpected(row.error());
                    if (!row->has_value()) break;
                    auto cmp = compare_values((**row)[ref_indices[0]], fk_vals[0]);
                    if (cmp.has_value() && *cmp == 0) {
                        found_match = true;
                        break;
                    }
                }
            }
        } else {
            SeqScanExecutor scan(ctx, ref_table);
            if (auto r = scan.init(); !r) return std::unexpected(r.error());
            while (true) {
                auto row = scan.next();
                if (!row) return std::unexpected(row.error());
                if (!row->has_value()) break;
                bool all_eq = true;
                for (std::size_t k = 0; k < ref_indices.size(); ++k) {
                    auto cmp = compare_values((**row)[ref_indices[k]], fk_vals[k]);
                    if (!cmp.has_value() || *cmp != 0) {
                        all_eq = false;
                        break;
                    }
                }
                if (all_eq) {
                    found_match = true;
                    break;
                }
            }
        }

        if (!found_match) {
            return make_error(ErrorCode::ConstraintViolation,
                              "Foreign key constraint violated on table '" + table.name +
                                  "' referencing '" + fk.ref_table + "'");
        }
    }
    return {};
}

Result<void> enforce_foreign_keys_on_delete(ExecutionContext ctx, const TableInfo& parent_table,
                                            const Tuple& deleted_tuple)
{
    if (ctx.catalog == nullptr) {
        return {};
    }
    const std::string parent_lower = to_lower_ascii(parent_table.name);
    for (const auto& tname : ctx.catalog->list_tables()) {
        auto child_table = ctx.catalog->get_table(tname);
        if (child_table == nullptr || child_table->foreign_keys.empty()) {
            continue;
        }
        for (const auto& fk : child_table->foreign_keys) {
            if (to_lower_ascii(fk.ref_table) != parent_lower) {
                continue;
            }
            std::vector<std::size_t> ref_indices;
            if (fk.ref_columns.empty()) {
                for (std::size_t i = 0; i < parent_table.columns.size(); ++i) {
                    if (parent_table.columns[i].primary_key) ref_indices.push_back(i);
                }
            } else {
                for (const auto& rc : fk.ref_columns) {
                    if (auto ri = parent_table.find_column(rc)) ref_indices.push_back(*ri);
                }
            }
            std::vector<std::size_t> child_indices;
            for (const auto& cc : fk.columns) {
                if (auto ci = child_table->find_column(cc)) child_indices.push_back(*ci);
            }
            if (ref_indices.size() != child_indices.size() || ref_indices.empty()) {
                continue;
            }

            // Build filter predicate matching the deleted parent key.
            std::vector<Value> parent_vals;
            for (std::size_t ri : ref_indices) {
                parent_vals.push_back(deleted_tuple[ri]);
            }

            std::vector<std::pair<RID, Tuple>> matching_children;
            SeqScanExecutor scan(ctx, child_table);
            if (auto r = scan.init(); !r) return std::unexpected(r.error());
            while (true) {
                auto row = scan.next();
                if (!row) return std::unexpected(row.error());
                if (!row->has_value()) break;
                bool all_eq = true;
                for (std::size_t k = 0; k < child_indices.size(); ++k) {
                    auto cmp = compare_values((**row)[child_indices[k]], parent_vals[k]);
                    if (!cmp.has_value() || *cmp != 0) {
                        all_eq = false;
                        break;
                    }
                }
                if (all_eq) {
                    matching_children.emplace_back(scan.last_rid(), std::move(**row));
                }
            }

            if (matching_children.empty()) {
                continue;
            }
            if (!fk.on_delete_cascade) {
                return make_error(ErrorCode::ConstraintViolation,
                                  "Foreign key constraint prevents DELETE on '" +
                                      parent_table.name + "' (referenced by '" +
                                      child_table->name + "')");
            }
            // ON DELETE CASCADE: build a simple equality predicate on matching child rows and delete.
            // Use a custom single-pass executor over matching_children's RIDs.
            struct RidScanExecutor : public Executor {
                std::vector<std::string> cols;
                std::vector<std::pair<RID, Tuple>> items;
                std::size_t idx{0};
                RID cur_rid{};
                Result<void> init() override
                {
                    idx = 0;
                    return {};
                }
                Result<std::optional<Tuple>> next() override
                {
                    if (idx >= items.size()) return std::nullopt;
                    cur_rid = items[idx].first;
                    return std::move(items[idx++].second);
                }
                const std::vector<std::string>& output_columns() const override { return cols; }
                RID last_rid() const noexcept override { return cur_rid; }
            };
            auto rid_scan = std::make_unique<RidScanExecutor>();
            rid_scan->items = std::move(matching_children);
            DeleteExecutor cascade_del(ctx, child_table, std::move(rid_scan));
            if (auto r = cascade_del.init(); !r) return std::unexpected(r.error());
            if (auto r = cascade_del.next(); !r) return std::unexpected(r.error());
        }
    }
    return {};
}

Result<void> apply_returning_projection(const std::shared_ptr<const TableInfo>& table,
                                        const std::vector<SelectItem>& returning,
                                        std::vector<Tuple> rows, const std::vector<Value>* params,
                                        QueryResult& res)
{
    if (returning.empty()) {
        return {};
    }
    std::vector<std::string> cols;
    cols.reserve(table->columns.size());
    for (const auto& c : table->columns) cols.push_back(c.name);
    auto mat = std::make_unique<MaterializedScanExecutor>(std::move(cols), std::move(rows));
    ProjectExecutor proj(std::move(mat), table, returning, params);
    if (auto r = proj.init(); !r) return r;
    res.columns = proj.output_columns();
    while (true) {
        auto row = proj.next();
        if (!row) return std::unexpected(row.error());
        if (!row->has_value()) break;
        res.rows.push_back(std::move(**row));
    }
    return {};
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

struct FtsEvalCache {
    std::shared_ptr<TableInfo> table;
    ExecutionContext ctx{};
    std::optional<std::size_t> fts_index_pos;
    std::optional<std::size_t> fts_col_idx;
    std::size_t total_docs{1};
    double avg_doc_len{1.0};
    std::unordered_map<std::string, std::unordered_map<std::string, std::size_t>> df_by_query;

    void init_corpus_stats()
    {
        if (table == nullptr) return;
        std::size_t count = 0;
        double total_len = 0.0;
        SeqScanExecutor scan(ctx, table);
        if (scan.init()) {
            Tuple row;
            while (true) {
                auto step = scan.next_into(row);
                if (!step || !*step) break;
                ++count;
                if (fts_col_idx.has_value() && *fts_col_idx < row.size() && !is_null(row[*fts_col_idx])) {
                    total_len += static_cast<double>(
                        index::FtsIndex::analyze_tokens(value_to_string(row[*fts_col_idx])).size());
                }
            }
        }
        total_docs = std::max<std::size_t>(count, 1);
        avg_doc_len = (count > 0 && total_len > 0.0) ? (total_len / static_cast<double>(count)) : 1.0;
    }

    const std::unordered_map<std::string, std::size_t>& get_or_compute_df(
        const std::string& query_text)
    {
        if (auto it = df_by_query.find(query_text); it != df_by_query.end()) {
            return it->second;
        }
        std::unordered_map<std::string, std::size_t> df_map;
        const auto fq = index::FtsIndex::parse_query(query_text);
        if (table != nullptr && fts_index_pos.has_value()) {
            auto tree = open_index_tree(ctx, table.get(), *fts_index_pos);
            for (const auto& t : fq.terms) {
                auto cnt = index::FtsIndex::doc_frequency(tree, t);
                df_map[t] = (cnt && *cnt > 0) ? *cnt : 1;
            }
            for (const auto& p : fq.prefixes) {
                auto cnt = index::FtsIndex::prefix_doc_frequency(tree, p);
                df_map[p + "*"] = (cnt && *cnt > 0) ? *cnt : 1;
            }
        } else {
            for (const auto& t : fq.terms) df_map[t] = 1;
            for (const auto& p : fq.prefixes) df_map[p + "*"] = 1;
        }
        auto [ins, _] = df_by_query.emplace(query_text, std::move(df_map));
        return ins->second;
    }
};

thread_local FtsEvalCache* g_fts_eval_cache = nullptr;

inline FtsEvalCache* current_fts_eval_cache() noexcept
{
    return g_fts_eval_cache;
}

struct ScopedFtsEvalCache {
    FtsEvalCache* prev{nullptr};
    explicit ScopedFtsEvalCache(FtsEvalCache* cur) noexcept : prev(g_fts_eval_cache)
    {
        g_fts_eval_cache = cur;
    }
    ~ScopedFtsEvalCache() noexcept { g_fts_eval_cache = prev; }
};

bool expr_has_match_call(const Expr& expr)
{
    return std::visit(
        [](const auto& node) -> bool {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, FunctionCallExpr>) {
                if (node.name == "match") return true;
                for (const auto& a : node.args) {
                    if (a && expr_has_match_call(*a)) return true;
                }
                return false;
            } else if constexpr (std::is_same_v<N, UnaryExpr>) {
                return node.operand && expr_has_match_call(*node.operand);
            } else if constexpr (std::is_same_v<N, BinaryExpr>) {
                return (node.left && expr_has_match_call(*node.left)) ||
                       (node.right && expr_has_match_call(*node.right));
            } else if constexpr (std::is_same_v<N, CastExpr>) {
                return node.expr && expr_has_match_call(*node.expr);
            } else if constexpr (std::is_same_v<N, CaseExpr>) {
                if (node.operand && expr_has_match_call(*node.operand)) return true;
                for (const auto& b : node.branches) {
                    if ((b.when_expr && expr_has_match_call(*b.when_expr)) ||
                        (b.then_expr && expr_has_match_call(*b.then_expr))) {
                        return true;
                    }
                }
                return node.else_expr && expr_has_match_call(*node.else_expr);
            } else {
                return false;
            }
        },
        expr.node);
}

bool expr_tree_has_match_call(const SelectStmt& stmt)
{
    for (const auto& item : stmt.select_list) {
        if (item.expr && expr_has_match_call(*item.expr)) return true;
    }
    if (stmt.where_clause && expr_has_match_call(*stmt.where_clause)) return true;
    if (stmt.having_clause && expr_has_match_call(*stmt.having_clause)) return true;
    for (const auto& ob : stmt.order_by) {
        if (ob.expr && expr_has_match_call(*ob.expr)) return true;
    }
    return false;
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
    if (const auto* param = std::get_if<ParamExpr>(&expr.node)) {
        return "$" + std::to_string(param->index + 1);
    }
    if (const auto* fn = std::get_if<FunctionCallExpr>(&expr.node)) {
        std::string out = fn->name + "(";
        if (fn->is_star) {
            out += "*";
        } else {
            if (fn->distinct) {
                out += "distinct ";
            }
            for (std::size_t i = 0; i < fn->args.size(); ++i) {
                if (i > 0) out += ",";
                out += expr_display_name(*fn->args[i]);
            }
        }
        out.push_back(')');
        if (fn->window_spec.has_value()) {
            out += " over(";
            if (!fn->window_spec->partition_by.empty()) {
                out += "partition by ";
                for (std::size_t i = 0; i < fn->window_spec->partition_by.size(); ++i) {
                    if (i > 0) out += ",";
                    out += expr_display_name(*fn->window_spec->partition_by[i]);
                }
            }
            if (!fn->window_spec->order_by.empty()) {
                if (!fn->window_spec->partition_by.empty()) out.push_back(' ');
                out += "order by ";
                for (std::size_t i = 0; i < fn->window_spec->order_by.size(); ++i) {
                    if (i > 0) out += ",";
                    const auto& ob = fn->window_spec->order_by[i];
                    out += ob.expr ? expr_display_name(*ob.expr) : ob.column_name;
                    out += ob.ascending ? " asc" : " desc";
                }
            }
            out.push_back(')');
        }
        return out;
    }
    if (const auto* cast = std::get_if<CastExpr>(&expr.node)) {
        return "cast(" + expr_display_name(*cast->expr) + " as " +
               std::string(data_type_to_string(cast->target_type)) + ")";
    }
    if (const auto* lit = std::get_if<LiteralExpr>(&expr.node)) {
        return value_to_string(lit->value);
    }
    return "expr";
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

bool is_aggregate_function(std::string_view name) noexcept
{
    return name == "count" || name == "sum" || name == "avg" || name == "min" || name == "max";
}

bool sql_like_match(std::string_view text, std::string_view pattern, bool case_insensitive) noexcept
{
    auto eq_char = [case_insensitive](char a, char b) noexcept {
        if (!case_insensitive) return a == b;
        return std::tolower(static_cast<unsigned char>(a)) ==
               std::tolower(static_cast<unsigned char>(b));
    };
    std::size_t ti = 0;
    std::size_t pi = 0;
    std::size_t star_pi = std::string_view::npos;
    std::size_t star_ti = 0;

    while (ti < text.size()) {
        if (pi < pattern.size() && pattern[pi] == '\\' && pi + 1 < pattern.size()) {
            if (eq_char(text[ti], pattern[pi + 1])) {
                ++ti;
                pi += 2;
                continue;
            }
        } else if (pi < pattern.size() && pattern[pi] == '%') {
            star_pi = pi++;
            star_ti = ti;
            continue;
        } else if (pi < pattern.size() && (pattern[pi] == '_' || eq_char(text[ti], pattern[pi]))) {
            ++ti;
            ++pi;
            continue;
        }
        if (star_pi != std::string_view::npos) {
            pi = star_pi + 1;
            ti = ++star_ti;
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '%') {
        ++pi;
    }
    return pi == pattern.size();
}

std::string serialize_value_key(const Value& val)
{
    // Normalize INT64/DOUBLE numeric equality by encoding integer-valued doubles identically if needed;
    // for standard SQL keys, BinaryWriter gives deterministic byte encoding.
    const std::size_t sz = serialized_value_size(val);
    std::vector<std::byte> buf(sz);
    BinaryWriter w(buf);
    (void)w.write_value(val);
    return std::string(reinterpret_cast<const char*>(buf.data()), buf.size());
}

std::string serialize_tuple_key(const Tuple& tuple)
{
    auto bytes = serialize_tuple(tuple);
    if (!bytes) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size());
}

// Lightweight JSON path extractor supporting $.key.nested[0]
std::optional<Value> extract_json_path(std::string_view json, std::string_view path)
{
    auto skip_ws = [&](std::size_t& p) {
        while (p < json.size() &&
               (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) {
            ++p;
        }
    };
    auto read_json_string = [&](std::size_t& p) -> std::optional<std::string> {
        if (p >= json.size() || json[p] != '"') return std::nullopt;
        ++p;
        std::string out;
        while (p < json.size()) {
            char c = json[p++];
            if (c == '"') return out;
            if (c == '\\' && p < json.size()) {
                char e = json[p++];
                switch (e) {
                case '"': case '\\': case '/': out.push_back(e); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return std::nullopt;
    };
    std::function<std::optional<std::size_t>(std::size_t)> find_value_end =
        [&](std::size_t p) -> std::optional<std::size_t> {
        skip_ws(p);
        if (p >= json.size()) return std::nullopt;
        char c = json[p];
        if (c == '"') {
            auto s = read_json_string(p);
            return s ? std::optional<std::size_t>(p) : std::nullopt;
        }
        if (c == '{' || c == '[') {
            char close = (c == '{') ? '}' : ']';
            int depth = 1;
            ++p;
            while (p < json.size() && depth > 0) {
                if (json[p] == '"') {
                    if (!read_json_string(p)) return std::nullopt;
                } else if (json[p] == c) {
                    ++depth;
                    ++p;
                } else if (json[p] == close) {
                    --depth;
                    ++p;
                } else {
                    ++p;
                }
            }
            return (depth == 0) ? std::optional<std::size_t>(p) : std::nullopt;
        }
        while (p < json.size() && json[p] != ',' && json[p] != '}' && json[p] != ']' &&
               json[p] != ' ' && json[p] != '\t' && json[p] != '\r' && json[p] != '\n') {
            ++p;
        }
        return p;
    };

    if (!path.empty() && path.front() == '$') {
        path.remove_prefix(1);
    }
    std::size_t pos = 0;
    skip_ws(pos);

    while (!path.empty()) {
        if (path.front() == '.') {
            path.remove_prefix(1);
            std::size_t seg_end = path.find_first_of(".[");
            std::string_view key = (seg_end == std::string_view::npos) ? path : path.substr(0, seg_end);
            path = (seg_end == std::string_view::npos) ? std::string_view{} : path.substr(seg_end);

            skip_ws(pos);
            if (pos >= json.size() || json[pos] != '{') return std::nullopt;
            ++pos;
            bool found = false;
            while (pos < json.size()) {
                skip_ws(pos);
                if (pos < json.size() && json[pos] == '}') break;
                auto k = read_json_string(pos);
                if (!k) return std::nullopt;
                skip_ws(pos);
                if (pos >= json.size() || json[pos] != ':') return std::nullopt;
                ++pos;
                skip_ws(pos);
                if (*k == key) {
                    found = true;
                    break;
                }
                auto end_p = find_value_end(pos);
                if (!end_p) return std::nullopt;
                pos = *end_p;
                skip_ws(pos);
                if (pos < json.size() && json[pos] == ',') ++pos;
            }
            if (!found) return std::nullopt;
        } else if (path.front() == '[') {
            std::size_t rb = path.find(']');
            if (rb == std::string_view::npos) return std::nullopt;
            std::string_view idx_sv = path.substr(1, rb - 1);
            path.remove_prefix(rb + 1);
            std::size_t target_idx = 0;
            for (char ch : idx_sv) {
                if (ch < '0' || ch > '9') return std::nullopt;
                target_idx = target_idx * 10 + static_cast<std::size_t>(ch - '0');
            }
            skip_ws(pos);
            if (pos >= json.size() || json[pos] != '[') return std::nullopt;
            ++pos;
            std::size_t cur_idx = 0;
            bool found = false;
            while (pos < json.size()) {
                skip_ws(pos);
                if (pos < json.size() && json[pos] == ']') break;
                if (cur_idx == target_idx) {
                    found = true;
                    break;
                }
                auto end_p = find_value_end(pos);
                if (!end_p) return std::nullopt;
                pos = *end_p;
                skip_ws(pos);
                if (pos < json.size() && json[pos] == ',') ++pos;
                ++cur_idx;
            }
            if (!found) return std::nullopt;
        } else {
            return std::nullopt;
        }
    }

    skip_ws(pos);
    if (pos >= json.size()) return std::nullopt;
    if (json[pos] == '"') {
        auto s = read_json_string(pos);
        if (!s) return std::nullopt;
        return Value{std::move(*s)};
    }
    auto end_p = find_value_end(pos);
    if (!end_p) return std::nullopt;
    std::string_view token = json.substr(pos, *end_p - pos);
    if (token == "null") return Value{std::monostate{}};
    if (token == "true") return Value{true};
    if (token == "false") return Value{false};
    if (!token.empty() && (token[0] == '{' || token[0] == '[')) {
        return Value{JsonValue{std::string(token)}};
    }
    // Try integer then double
    if (!token.empty() && (token[0] == '-' || std::isdigit(static_cast<unsigned char>(token[0])))) {
        if (token.find('.') == std::string_view::npos && token.find('e') == std::string_view::npos &&
            token.find('E') == std::string_view::npos) {
            try {
                return Value{static_cast<int64_t>(std::stoll(std::string(token)))};
            } catch (...) {
            }
        }
        try {
            return Value{std::stod(std::string(token))};
        } catch (...) {
        }
    }
    return Value{std::string(token)};
}

} // namespace

// ---- Expression Evaluator ----

Result<Value> evaluate_expr(const Expr& expr, const TableInfo* schema, const Tuple* tuple,
                            const std::vector<Value>* params,
                            const SubqueryEvaluator* subquery_eval,
                            const OuterRowContext* outer_ctx)
{
    if (const auto* lit = std::get_if<LiteralExpr>(&expr.node)) {
        return lit->value;
    }
    if (const auto* param = std::get_if<ParamExpr>(&expr.node)) {
        if (params == nullptr || param->index >= params->size()) {
            return make_error(ErrorCode::InvalidArgument,
                              "Missing bound parameter $" + std::to_string(param->index + 1));
        }
        return (*params)[param->index];
    }

    if (const auto* col = std::get_if<ColumnRefExpr>(&expr.node)) {
        if (schema != nullptr && tuple != nullptr) {
            auto idx = schema->resolve_column(col->table_name, col->column_name);
            if (idx.has_value()) {
                if (*idx >= tuple->size()) {
                    return make_error(ErrorCode::CorruptPage,
                                      "Tuple column count shorter than schema");
                }
                return (*tuple)[*idx];
            }
            for (const OuterRowContext* cur = outer_ctx; cur != nullptr; cur = cur->parent) {
                if (cur->schema != nullptr && cur->tuple != nullptr) {
                    auto oidx = cur->schema->resolve_column(col->table_name, col->column_name);
                    if (oidx.has_value()) {
                        if (*oidx >= cur->tuple->size()) {
                            return make_error(ErrorCode::CorruptPage,
                                              "Outer tuple column count shorter than schema");
                        }
                        return (*cur->tuple)[*oidx];
                    }
                }
            }
            return std::unexpected(idx.error());
        }
        for (const OuterRowContext* cur = outer_ctx; cur != nullptr; cur = cur->parent) {
            if (cur->schema != nullptr && cur->tuple != nullptr) {
                auto oidx = cur->schema->resolve_column(col->table_name, col->column_name);
                if (oidx.has_value()) {
                    if (*oidx >= cur->tuple->size()) {
                        return make_error(ErrorCode::CorruptPage,
                                          "Outer tuple column count shorter than schema");
                    }
                    return (*cur->tuple)[*oidx];
                }
            }
        }
        return make_error(ErrorCode::SemanticError,
                          "Column reference '" + col->column_name +
                              "' is not valid in constant context");
    }

    if (const auto* un = std::get_if<UnaryExpr>(&expr.node)) {
        auto val = evaluate_expr(*un->operand, schema, tuple, params, subquery_eval, outer_ctx);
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

            auto lv = evaluate_expr(*bin->left, schema, tuple, params, subquery_eval, outer_ctx);
            if (!lv) return lv;
            auto lb = to_tribool(*lv);
            if (!lb) return std::unexpected(lb.error());

            if (bin->op == BinaryOp::AND && lb->has_value() && !**lb) {
                return Value{false};
            }
            if (bin->op == BinaryOp::OR && lb->has_value() && **lb) {
                return Value{true};
            }

            auto rv = evaluate_expr(*bin->right, schema, tuple, params, subquery_eval, outer_ctx);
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

        auto lv = evaluate_expr(*bin->left, schema, tuple, params, subquery_eval, outer_ctx);
        if (!lv) return lv;
        auto rv = evaluate_expr(*bin->right, schema, tuple, params, subquery_eval, outer_ctx);
        if (!rv) return rv;

        if (is_null(*lv) || is_null(*rv)) {
            return Value{std::monostate{}};
        }

        if (bin->op == BinaryOp::CONCAT) {
            return Value{value_to_string(*lv) + value_to_string(*rv)};
        }

        if (bin->op == BinaryOp::LIKE || bin->op == BinaryOp::ILIKE ||
            bin->op == BinaryOp::NOT_LIKE || bin->op == BinaryOp::NOT_ILIKE) {
            const bool ci = (bin->op == BinaryOp::ILIKE || bin->op == BinaryOp::NOT_ILIKE);
            const bool neg = (bin->op == BinaryOp::NOT_LIKE || bin->op == BinaryOp::NOT_ILIKE);
            const bool matched = sql_like_match(value_to_string(*lv), value_to_string(*rv), ci);
            return Value{neg ? !matched : matched};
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
        const bool l_dec = std::holds_alternative<NumericValue>(*lv);
        const bool r_dec = std::holds_alternative<NumericValue>(*rv);
        const bool l_int = std::holds_alternative<int64_t>(*lv);
        const bool r_int = std::holds_alternative<int64_t>(*rv);
        const bool l_num = l_int || l_dec || std::holds_alternative<double>(*lv);
        const bool r_num = r_int || r_dec || std::holds_alternative<double>(*rv);

        if ((l_dec || r_dec) && (l_dec || l_int) && (r_dec || r_int) &&
            bin->op != BinaryOp::MOD) {
            auto la = l_dec ? std::optional<NumericValue>(std::get<NumericValue>(*lv))
                            : parse_numeric(std::to_string(std::get<int64_t>(*lv)));
            auto ra = r_dec ? std::optional<NumericValue>(std::get<NumericValue>(*rv))
                            : parse_numeric(std::to_string(std::get<int64_t>(*rv)));
            if (!la.has_value() || !ra.has_value()) {
                return make_error(ErrorCode::InvalidArgument, "NUMERIC conversion overflow");
            }
            std::optional<NumericValue> res_n;
            switch (bin->op) {
            case BinaryOp::ADD:
                res_n = numeric_add(*la, *ra);
                break;
            case BinaryOp::SUB:
                res_n = numeric_sub(*la, *ra);
                break;
            case BinaryOp::MUL:
                res_n = numeric_mul(*la, *ra);
                break;
            case BinaryOp::DIV:
                if (compare_numeric(*ra, NumericValue{0, 0, 0}) == 0) {
                    return make_error(ErrorCode::InvalidArgument, "Division by zero");
                }
                res_n = numeric_div(*la, *ra);
                break;
            default:
                break;
            }
            if (!res_n.has_value()) {
                return make_error(ErrorCode::InvalidArgument, "NUMERIC arithmetic overflow");
            }
            return Value{*res_n};
        }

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
            const auto to_dbl = [](const Value& v) -> double {
                if (const auto* i = std::get_if<int64_t>(&v)) return static_cast<double>(*i);
                if (const auto* n = std::get_if<NumericValue>(&v)) return numeric_to_double(*n);
                return std::get<double>(v);
            };
            const double a = to_dbl(*lv);
            const double b = to_dbl(*rv);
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

    if (const auto* cast = std::get_if<CastExpr>(&expr.node)) {
        auto val = evaluate_expr(*cast->expr, schema, tuple, params, subquery_eval, outer_ctx);
        if (!val) return val;
        if (is_null(*val)) return Value{std::monostate{}};
        if (auto coerced = coerce_value(*val, cast->target_type); coerced.has_value()) {
            if (cast->target_type == DataType::NUMERIC && cast->target_scale >= 0) {
                if (const auto* nv = std::get_if<NumericValue>(&*coerced)) {
                    auto rs = rescale_numeric(*nv, static_cast<uint8_t>(cast->target_scale));
                    if (!rs.has_value()) {
                        return make_error(ErrorCode::InvalidArgument,
                                          "NUMERIC rescale overflow in CAST");
                    }
                    return Value{*rs};
                }
            }
            return *coerced;
        }
        const std::string s = value_to_string(*val);
        switch (cast->target_type) {
        case DataType::VARCHAR:
            return Value{s};
        case DataType::INT64:
            if (const auto* d = std::get_if<double>(&*val)) {
                return Value{static_cast<int64_t>(*d)};
            }
            if (const auto* b = std::get_if<bool>(&*val)) {
                return Value{static_cast<int64_t>(*b ? 1 : 0)};
            }
            try {
                std::size_t pos = 0;
                int64_t v = std::stoll(s, &pos);
                if (pos == s.size()) return Value{v};
            } catch (...) {
            }
            return make_error(ErrorCode::InvalidArgument, "Cannot CAST '" + s + "' to INT64");
        case DataType::DOUBLE:
            if (const auto* b = std::get_if<bool>(&*val)) {
                return Value{static_cast<double>(*b ? 1.0 : 0.0)};
            }
            try {
                std::size_t pos = 0;
                double v = std::stod(s, &pos);
                if (pos == s.size()) return Value{v};
            } catch (...) {
            }
            return make_error(ErrorCode::InvalidArgument, "Cannot CAST '" + s + "' to DOUBLE");
        case DataType::BOOL: {
            if (const auto* i = std::get_if<int64_t>(&*val)) return Value{*i != 0};
            const std::string low = to_lower_ascii(s);
            if (low == "true" || low == "1" || low == "t" || low == "yes") return Value{true};
            if (low == "false" || low == "0" || low == "f" || low == "no") return Value{false};
            return make_error(ErrorCode::InvalidArgument, "Cannot CAST '" + s + "' to BOOL");
        }
        default:
            return make_error(ErrorCode::InvalidArgument,
                              "Cannot CAST value to " +
                                  std::string(data_type_to_string(cast->target_type)));
        }
    }

    if (const auto* ce = std::get_if<CaseExpr>(&expr.node)) {
        std::optional<Value> op_val;
        if (ce->operand != nullptr) {
            auto ov = evaluate_expr(*ce->operand, schema, tuple, params, subquery_eval, outer_ctx);
            if (!ov) return ov;
            op_val = std::move(*ov);
        }
        for (const auto& br : ce->branches) {
            auto wv = evaluate_expr(*br.when_expr, schema, tuple, params, subquery_eval, outer_ctx);
            if (!wv) return wv;
            bool match = false;
            if (op_val.has_value()) {
                auto cmp = compare_values(*op_val, *wv);
                match = cmp.has_value() && *cmp == 0;
            } else {
                if (const auto* b = std::get_if<bool>(&*wv)) {
                    match = *b;
                }
            }
            if (match) {
                return evaluate_expr(*br.then_expr, schema, tuple, params, subquery_eval, outer_ctx);
            }
        }
        if (ce->else_expr != nullptr) {
            return evaluate_expr(*ce->else_expr, schema, tuple, params, subquery_eval, outer_ctx);
        }
        return Value{std::monostate{}};
    }

    if (const auto* inl = std::get_if<InListExpr>(&expr.node)) {
        auto lhs = evaluate_expr(*inl->expr, schema, tuple, params, subquery_eval, outer_ctx);
        if (!lhs) return lhs;
        if (is_null(*lhs)) return Value{std::monostate{}};
        bool saw_null = false;
        for (const auto& item : inl->list) {
            auto rv = evaluate_expr(*item, schema, tuple, params, subquery_eval, outer_ctx);
            if (!rv) return rv;
            if (is_null(*rv)) {
                saw_null = true;
                continue;
            }
            auto cmp = compare_values(*lhs, *rv);
            if (cmp.has_value() && *cmp == 0) {
                return Value{!inl->negated};
            }
        }
        if (saw_null) return Value{std::monostate{}};
        return Value{inl->negated};
    }

    if (const auto* bw = std::get_if<BetweenExpr>(&expr.node)) {
        auto val = evaluate_expr(*bw->expr, schema, tuple, params, subquery_eval, outer_ctx);
        if (!val) return val;
        auto lo = evaluate_expr(*bw->low, schema, tuple, params, subquery_eval, outer_ctx);
        if (!lo) return lo;
        auto hi = evaluate_expr(*bw->high, schema, tuple, params, subquery_eval, outer_ctx);
        if (!hi) return hi;
        if (is_null(*val) || is_null(*lo) || is_null(*hi)) {
            return Value{std::monostate{}};
        }
        auto c1 = compare_values(*val, *lo);
        auto c2 = compare_values(*val, *hi);
        if (!c1 || !c2) {
            return make_error(ErrorCode::SemanticError, "Incompatible types in BETWEEN");
        }
        const bool in_range = (*c1 >= 0 && *c2 <= 0);
        return Value{bw->negated ? !in_range : in_range};
    }

    if (const auto* sub = std::get_if<SubqueryExpr>(&expr.node)) {
        if (subquery_eval == nullptr || !(*subquery_eval)) {
            return make_error(ErrorCode::SemanticError, "Subquery not allowed in this context");
        }
        OuterRowContext cur_outer{schema, tuple, outer_ctx};
        auto qr = (*subquery_eval)(*sub->subquery, &cur_outer);
        if (!qr) return std::unexpected(qr.error());
        if (qr->columns.size() != 1) {
            return make_error(ErrorCode::SemanticError,
                              "Scalar subquery must return exactly 1 column");
        }
        if (qr->rows.empty()) {
            return Value{std::monostate{}};
        }
        if (qr->rows.size() > 1) {
            return make_error(ErrorCode::SemanticError,
                              "Scalar subquery returned more than one row");
        }
        return qr->rows[0][0];
    }

    if (const auto* insub = std::get_if<InSubqueryExpr>(&expr.node)) {
        if (subquery_eval == nullptr || !(*subquery_eval)) {
            return make_error(ErrorCode::SemanticError, "Subquery not allowed in this context");
        }
        auto lhs = evaluate_expr(*insub->expr, schema, tuple, params, subquery_eval, outer_ctx);
        if (!lhs) return lhs;
        if (is_null(*lhs)) return Value{std::monostate{}};
        OuterRowContext cur_outer{schema, tuple, outer_ctx};
        auto qr = (*subquery_eval)(*insub->subquery, &cur_outer);
        if (!qr) return std::unexpected(qr.error());
        if (qr->columns.size() != 1) {
            return make_error(ErrorCode::SemanticError,
                              "IN subquery must return exactly 1 column");
        }
        bool saw_null = false;
        for (const auto& r : qr->rows) {
            if (is_null(r[0])) {
                saw_null = true;
                continue;
            }
            auto cmp = compare_values(*lhs, r[0]);
            if (cmp.has_value() && *cmp == 0) {
                return Value{!insub->negated};
            }
        }
        if (saw_null) return Value{std::monostate{}};
        return Value{insub->negated};
    }

    if (const auto* ex = std::get_if<ExistsExpr>(&expr.node)) {
        if (subquery_eval == nullptr || !(*subquery_eval)) {
            return make_error(ErrorCode::SemanticError, "EXISTS not allowed in this context");
        }
        OuterRowContext cur_outer{schema, tuple, outer_ctx};
        auto qr = (*subquery_eval)(*ex->subquery, &cur_outer);
        if (!qr) return std::unexpected(qr.error());
        const bool exists = !qr->rows.empty();
        return Value{ex->negated ? !exists : exists};
    }

    if (const auto* fn = std::get_if<FunctionCallExpr>(&expr.node)) {
        // Window functions are precomputed by WindowExecutor and looked up by canonical display name.
        if (fn->window_spec.has_value()) {
            if (schema != nullptr && tuple != nullptr) {
                const std::string canonical = expr_display_name(expr);
                if (auto idx = schema->find_column(canonical); idx.has_value() && *idx < tuple->size()) {
                    return (*tuple)[*idx];
                }
            }
            return make_error(ErrorCode::SemanticError,
                              "Window function '" + fn->name + "' not valid in this context");
        }
        // Aggregate functions are precomputed by HashAggregateExecutor and looked up by display name.
        if (is_aggregate_function(fn->name)) {
            if (schema != nullptr && tuple != nullptr) {
                const std::string canonical = expr_display_name(expr);
                if (auto idx = schema->find_column(canonical); idx.has_value() && *idx < tuple->size()) {
                    return (*tuple)[*idx];
                }
            }
            return make_error(ErrorCode::SemanticError,
                              "Aggregate function '" + fn->name + "' not valid in this context");
        }

        // COALESCE / IFNULL
        if (fn->name == "coalesce" || fn->name == "ifnull") {
            if (fn->args.empty()) {
                return make_error(ErrorCode::SemanticError, fn->name + "() requires arguments");
            }
            for (const auto& a : fn->args) {
                auto v = evaluate_expr(*a, schema, tuple, params, subquery_eval, outer_ctx);
                if (!v) return v;
                if (!is_null(*v)) return v;
            }
            return Value{std::monostate{}};
        }

        // Evaluate all arguments for remaining scalar functions.
        std::vector<Value> args;
        args.reserve(fn->args.size());
        for (const auto& a : fn->args) {
            auto v = evaluate_expr(*a, schema, tuple, params, subquery_eval, outer_ctx);
            if (!v) return v;
            args.push_back(std::move(*v));
        }

        if (fn->name == "gen_random_uuid") {
            return Value{generate_random_uuid()};
        }
        if (fn->name == "match") {
            if (args.size() != 2) {
                return make_error(ErrorCode::SemanticError,
                                  "MATCH(col, query) requires 2 arguments");
            }
            if (is_null(args[0]) || is_null(args[1])) {
                return Value{0.0};
            }
            const std::string doc_text = value_to_string(args[0]);
            const std::string query_text = value_to_string(args[1]);
            if (auto* fts_cache = current_fts_eval_cache(); fts_cache != nullptr) {
                const auto& df_map = fts_cache->get_or_compute_df(query_text);
                return Value{index::FtsIndex::compute_bm25(
                    doc_text, query_text, fts_cache->total_docs, fts_cache->avg_doc_len, df_map)};
            }
            const auto analyzed = index::FtsIndex::analyze_tokens(doc_text);
            const auto fq = index::FtsIndex::parse_query(query_text);
            std::unordered_map<std::string, std::size_t> df_map;
            for (const auto& t : fq.terms) df_map[t] = 1;
            for (const auto& p : fq.prefixes) df_map[p + "*"] = 1;
            const double avgdl = analyzed.empty() ? 1.0 : static_cast<double>(analyzed.size());
            return Value{index::FtsIndex::compute_bm25(doc_text, query_text, 1, avgdl, df_map)};
        }
        if (fn->name == "nullif") {
            if (args.size() != 2) {
                return make_error(ErrorCode::SemanticError, "NULLIF requires 2 arguments");
            }
            auto cmp = compare_values(args[0], args[1]);
            if (cmp.has_value() && *cmp == 0) return Value{std::monostate{}};
            return args[0];
        }

        if (fn->name == "now" || fn->name == "current_timestamp") {
            const auto now = std::chrono::system_clock::now();
            const int64_t micros =
                std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch())
                    .count();
            return Value{TimestampValue{micros}};
        }
        if (fn->name == "current_date") {
            const auto now = std::chrono::system_clock::now();
            const int64_t secs =
                std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
            return Value{DateValue{static_cast<int32_t>(secs / 86400)}};
        }

        if (fn->name == "concat") {
            std::string out;
            for (const auto& a : args) {
                if (!is_null(a)) out += value_to_string(a);
            }
            return Value{std::move(out)};
        }

        // For remaining scalar functions, propagate NULL on any NULL argument.
        for (const auto& a : args) {
            if (is_null(a)) return Value{std::monostate{}};
        }

        auto as_double = [](const Value& v) -> std::optional<double> {
            if (const auto* i = std::get_if<int64_t>(&v)) return static_cast<double>(*i);
            if (const auto* d = std::get_if<double>(&v)) return *d;
            return std::nullopt;
        };

        if (fn->name == "lower") {
            if (args.size() != 1) return make_error(ErrorCode::SemanticError, "LOWER expects 1 arg");
            return Value{to_lower_ascii(value_to_string(args[0]))};
        }
        if (fn->name == "upper") {
            if (args.size() != 1) return make_error(ErrorCode::SemanticError, "UPPER expects 1 arg");
            std::string s = value_to_string(args[0]);
            for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return Value{std::move(s)};
        }
        if (fn->name == "length" || fn->name == "char_length") {
            if (args.size() != 1) return make_error(ErrorCode::SemanticError, "LENGTH expects 1 arg");
            if (const auto* bl = std::get_if<BlobValue>(&args[0])) {
                return Value{static_cast<int64_t>(bl->data.size())};
            }
            return Value{static_cast<int64_t>(value_to_string(args[0]).size())};
        }
        if (fn->name == "trim" || fn->name == "ltrim" || fn->name == "rtrim") {
            if (args.size() != 1) return make_error(ErrorCode::SemanticError, "TRIM expects 1 arg");
            std::string s = value_to_string(args[0]);
            auto is_ws = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
            std::size_t start = 0;
            std::size_t end = s.size();
            if (fn->name != "rtrim") {
                while (start < end && is_ws(s[start])) ++start;
            }
            if (fn->name != "ltrim") {
                while (end > start && is_ws(s[end - 1])) --end;
            }
            return Value{s.substr(start, end - start)};
        }
        if (fn->name == "substr" || fn->name == "substring") {
            if (args.size() < 2 || args.size() > 3) {
                return make_error(ErrorCode::SemanticError, "SUBSTR expects 2 or 3 args");
            }
            const std::string s = value_to_string(args[0]);
            const auto* pos_p = std::get_if<int64_t>(&args[1]);
            if (!pos_p) return make_error(ErrorCode::SemanticError, "SUBSTR start must be INT");
            const std::size_t start = (*pos_p <= 1) ? 0 : static_cast<std::size_t>(*pos_p - 1);
            if (start >= s.size()) return Value{std::string{}};
            if (args.size() == 3) {
                const auto* len_p = std::get_if<int64_t>(&args[2]);
                if (!len_p) return make_error(ErrorCode::SemanticError, "SUBSTR len must be INT");
                if (*len_p <= 0) return Value{std::string{}};
                return Value{s.substr(start, static_cast<std::size_t>(*len_p))};
            }
            return Value{s.substr(start)};
        }
        if (fn->name == "replace") {
            if (args.size() != 3) return make_error(ErrorCode::SemanticError, "REPLACE expects 3 args");
            std::string s = value_to_string(args[0]);
            const std::string from = value_to_string(args[1]);
            const std::string to = value_to_string(args[2]);
            if (!from.empty()) {
                std::size_t p = 0;
                while ((p = s.find(from, p)) != std::string::npos) {
                    s.replace(p, from.size(), to);
                    p += to.size();
                }
            }
            return Value{std::move(s)};
        }
        if (fn->name == "left" || fn->name == "right") {
            if (args.size() != 2) return make_error(ErrorCode::SemanticError, "LEFT/RIGHT expects 2 args");
            const std::string s = value_to_string(args[0]);
            const auto* n = std::get_if<int64_t>(&args[1]);
            if (!n || *n < 0) return make_error(ErrorCode::SemanticError, "LEFT/RIGHT length must be >= 0");
            const std::size_t cnt = std::min<std::size_t>(s.size(), static_cast<std::size_t>(*n));
            return Value{fn->name == "left" ? s.substr(0, cnt) : s.substr(s.size() - cnt)};
        }
        if (fn->name == "instr" || fn->name == "strpos") {
            if (args.size() != 2) return make_error(ErrorCode::SemanticError, "INSTR expects 2 args");
            const std::string hay = value_to_string(args[0]);
            const std::string needle = value_to_string(args[1]);
            const std::size_t p = hay.find(needle);
            return Value{static_cast<int64_t>(p == std::string::npos ? 0 : (p + 1))};
        }
        if (fn->name == "abs") {
            if (args.size() != 1) return make_error(ErrorCode::SemanticError, "ABS expects 1 arg");
            if (const auto* i = std::get_if<int64_t>(&args[0])) {
                return Value{*i < 0 ? -*i : *i};
            }
            if (const auto* d = std::get_if<double>(&args[0])) {
                return Value{std::fabs(*d)};
            }
            return make_error(ErrorCode::SemanticError, "ABS requires numeric argument");
        }
        if (fn->name == "round") {
            if (args.size() < 1 || args.size() > 2) {
                return make_error(ErrorCode::SemanticError, "ROUND expects 1 or 2 args");
            }
            auto d = as_double(args[0]);
            if (!d) return make_error(ErrorCode::SemanticError, "ROUND requires numeric arg");
            int64_t places = 0;
            if (args.size() == 2) {
                const auto* p = std::get_if<int64_t>(&args[1]);
                if (!p) return make_error(ErrorCode::SemanticError, "ROUND places must be INT");
                places = *p;
            }
            const double factor = std::pow(10.0, static_cast<double>(places));
            return Value{std::round(*d * factor) / factor};
        }
        if (fn->name == "floor" || fn->name == "ceil" || fn->name == "ceiling" || fn->name == "sqrt") {
            if (args.size() != 1) return make_error(ErrorCode::SemanticError, fn->name + " expects 1 arg");
            auto d = as_double(args[0]);
            if (!d) return make_error(ErrorCode::SemanticError, fn->name + " requires numeric arg");
            if (fn->name == "floor") return Value{std::floor(*d)};
            if (fn->name == "sqrt") return Value{std::sqrt(*d)};
            return Value{std::ceil(*d)};
        }
        if (fn->name == "power" || fn->name == "pow" || fn->name == "mod") {
            if (args.size() != 2) return make_error(ErrorCode::SemanticError, fn->name + " expects 2 args");
            auto a = as_double(args[0]);
            auto b = as_double(args[1]);
            if (!a || !b) return make_error(ErrorCode::SemanticError, fn->name + " requires numeric args");
            if (fn->name == "mod") {
                if (*b == 0.0) return make_error(ErrorCode::InvalidArgument, "MOD by zero");
                return Value{std::fmod(*a, *b)};
            }
            return Value{std::pow(*a, *b)};
        }
        if (fn->name == "json_extract" || fn->name == "json_value") {
            if (args.size() != 2) {
                return make_error(ErrorCode::SemanticError, "JSON_EXTRACT expects 2 args");
            }
            const std::string jstr = value_to_string(args[0]);
            const std::string path = value_to_string(args[1]);
            auto extracted = extract_json_path(jstr, path);
            return extracted.has_value() ? *extracted : Value{std::monostate{}};
        }

        return make_error(ErrorCode::SemanticError, "Unknown function: " + fn->name);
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

Result<bool> Executor::next_into(Tuple& out)
{
    auto row = next();
    if (!row) {
        return std::unexpected(row.error());
    }
    if (!row->has_value()) {
        return false;
    }
    out = std::move(**row);
    return true;
}

Result<std::optional<Tuple>> SeqScanExecutor::next()
{
    Tuple row;
    auto ok = next_into(row);
    if (!ok) return std::unexpected(ok.error());
    if (!*ok) return std::nullopt;
    return row;
}

Result<bool> SeqScanExecutor::next_into(Tuple& out)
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
            if (auto dec = decode_mvcc_tuple_into(ctx_, *raw, out); !dec) {
                return std::unexpected(dec.error());
            }
            pad_tuple_to_schema(out, *table_);
            last_rid_ = rid;
            return true;
        }

        current_page_id_ = sp.next_page_id();
        current_slot_ = 0;
    }
    return false;
}

// ---- IndexScanExecutor ----

IndexScanExecutor::IndexScanExecutor(ExecutionContext ctx, std::shared_ptr<const TableInfo> table,
                                     IndexInfo index_info, std::optional<Value> low,
                                     std::optional<Value> high, bool low_inclusive,
                                     bool high_inclusive, bool descending)
    : ctx_(std::move(ctx))
    , table_(std::move(table))
    , index_info_(std::move(index_info))
    , low_(std::move(low))
    , high_(std::move(high))
    , low_inclusive_(low_inclusive)
    , high_inclusive_(high_inclusive)
    , descending_(descending)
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
    iter_ = tree_->range_scan(low_, high_, low_inclusive_, high_inclusive_, descending_);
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
    Tuple row;
    auto ok = next_into(row);
    if (!ok) return std::unexpected(ok.error());
    if (!*ok) return std::nullopt;
    return row;
}

Result<bool> IndexScanExecutor::next_into(Tuple& out)
{
    while (true) {
        auto entry = iter_.next();
        if (!entry) {
            return std::unexpected(entry.error());
        }
        if (!entry->has_value()) {
            return false;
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
                if (auto dec = decode_mvcc_tuple_into(ctx_, *raw, out); !dec) {
                    return std::unexpected(dec.error());
                }
                pad_tuple_to_schema(out, *table_);
                // Always report the head RID so parent DML executors update/delete the head slot.
                last_rid_ = head_rid;
                return true;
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

// ---- IndexOnlyScanExecutor ----

IndexOnlyScanExecutor::IndexOnlyScanExecutor(ExecutionContext ctx,
                                             std::shared_ptr<const TableInfo> table,
                                             IndexInfo index_info, std::optional<Value> low,
                                             std::optional<Value> high, bool low_inclusive,
                                             bool high_inclusive, bool descending)
    : ctx_(std::move(ctx))
    , table_(std::move(table))
    , index_info_(std::move(index_info))
    , low_(std::move(low))
    , high_(std::move(high))
    , low_inclusive_(low_inclusive)
    , high_inclusive_(high_inclusive)
    , descending_(descending)
{
    columns_.reserve(table_->columns.size());
    for (const auto& c : table_->columns) {
        columns_.push_back(c.name);
    }
}

Result<void> IndexOnlyScanExecutor::init()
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
    iter_ = tree_->range_scan(low_, high_, low_inclusive_, high_inclusive_, descending_);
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

Result<std::optional<Tuple>> IndexOnlyScanExecutor::next()
{
    Tuple row;
    auto ok = next_into(row);
    if (!ok) return std::unexpected(ok.error());
    if (!*ok) return std::nullopt;
    return row;
}

Result<bool> IndexOnlyScanExecutor::next_into(Tuple& out)
{
    while (true) {
        auto entry = iter_.next();
        if (!entry) {
            return std::unexpected(entry.error());
        }
        if (!entry->has_value()) {
            return false;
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
            // Only inspect the MVCC header — avoid deserializing full tuple payload or overflow pages.
            const auto hdr = transaction::MvccManager::decode_header(*raw);
            if (ctx_.txn_manager == nullptr ||
                ctx_.txn_manager->mvcc_manager().is_visible(hdr, ctx_.snapshot)) {
                if (ctx_.txn_manager != nullptr && ctx_.txn != nullptr &&
                    ctx_.txn->isolation_level == transaction::IsolationLevel::SERIALIZABLE) {
                    ctx_.txn_manager->mvcc_manager().record_siread_tuple(ctx_.txn->txn_id,
                                                                         head_rid);
                }
                out.assign(table_->columns.size(), Value{std::monostate{}});
                if (index_info_.column_index < out.size()) {
                    out[index_info_.column_index] = (*entry)->key;
                }
                last_rid_ = head_rid;
                return true;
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
                               std::shared_ptr<const TableInfo> schema, const Expr* predicate,
                               const std::vector<Value>* params,
                               const SubqueryEvaluator* subquery_eval,
                               const OuterRowContext* outer_ctx)
    : child_(std::move(child)),
      schema_(std::move(schema)),
      predicate_(predicate),
      params_(params),
      subquery_eval_(subquery_eval),
      outer_ctx_(outer_ctx)
{}

Result<void> FilterExecutor::init() { return child_->init(); }

Result<std::optional<Tuple>> FilterExecutor::next()
{
    Tuple row;
    auto ok = next_into(row);
    if (!ok) return std::unexpected(ok.error());
    if (!*ok) return std::nullopt;
    return row;
}

Result<bool> FilterExecutor::next_into(Tuple& out)
{
    while (true) {
        auto ok = child_->next_into(out);
        if (!ok || !*ok) {
            return ok;
        }
        if (predicate_ == nullptr) {
            return true;
        }
        auto val =
            evaluate_expr(*predicate_, schema_.get(), &out, params_, subquery_eval_, outer_ctx_);
        if (!val) {
            return std::unexpected(val.error());
        }
        if (const auto* b = std::get_if<bool>(&*val); b != nullptr && *b) {
            return true;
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
                                 const std::vector<SelectItem>& select_list,
                                 const std::vector<Value>* params,
                                 const SubqueryEvaluator* subquery_eval,
                                 const OuterRowContext* outer_ctx)
    : child_(std::move(child)),
      schema_(std::move(schema)),
      select_list_(select_list),
      params_(params),
      subquery_eval_(subquery_eval),
      outer_ctx_(outer_ctx)
{
    for (const auto& item : select_list_) {
        if (item.is_star) {
            const std::string filter_tbl = to_lower_ascii(item.star_table);
            for (const auto& col : schema_->columns) {
                if (!filter_tbl.empty()) {
                    const std::string q = col.table_qualifier.empty()
                                              ? to_lower_ascii(schema_->name)
                                              : to_lower_ascii(col.table_qualifier);
                    if (q != filter_tbl) {
                        continue;
                    }
                }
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
    Tuple projected;
    auto ok = next_into(projected);
    if (!ok) return std::unexpected(ok.error());
    if (!*ok) return std::nullopt;
    return projected;
}

Result<bool> ProjectExecutor::next_into(Tuple& out)
{
    auto ok = child_->next_into(child_buf_);
    if (!ok || !*ok) {
        return ok;
    }

    out.clear();
    if (out.capacity() < columns_.size()) {
        out.reserve(columns_.size());
    }
    for (const auto& item : select_list_) {
        if (item.is_star) {
            const std::string filter_tbl = to_lower_ascii(item.star_table);
            for (std::size_t i = 0; i < schema_->columns.size() && i < child_buf_.size(); ++i) {
                if (!filter_tbl.empty()) {
                    const auto& col = schema_->columns[i];
                    const std::string q = col.table_qualifier.empty()
                                              ? to_lower_ascii(schema_->name)
                                              : to_lower_ascii(col.table_qualifier);
                    if (q != filter_tbl) {
                        continue;
                    }
                }
                out.push_back(child_buf_[i]);
            }
        } else {
            auto val = evaluate_expr(*item.expr, schema_.get(), &child_buf_, params_,
                                     subquery_eval_, outer_ctx_);
            if (!val) {
                return std::unexpected(val.error());
            }
            out.push_back(std::move(*val));
        }
    }
    return true;
}

// ---- SortExecutor ----

namespace {

std::atomic<uint64_t> g_sort_run_counter{1};

uint64_t current_process_id() noexcept
{
#if defined(_WIN32)
    return static_cast<uint64_t>(_getpid());
#else
    return static_cast<uint64_t>(getpid());
#endif
}

struct TempRunFile {
    std::filesystem::path path;
    std::ifstream reader;

    TempRunFile() = default;
    TempRunFile(const TempRunFile&) = delete;
    TempRunFile& operator=(const TempRunFile&) = delete;
    TempRunFile(TempRunFile&& other) noexcept
        : path(std::move(other.path)), reader(std::move(other.reader))
    {
        other.path.clear();
    }
    TempRunFile& operator=(TempRunFile&& other) noexcept
    {
        if (this != &other) {
            remove();
            path = std::move(other.path);
            reader = std::move(other.reader);
            other.path.clear();
        }
        return *this;
    }
    ~TempRunFile() { remove(); }

    void remove() noexcept
    {
        if (reader.is_open()) {
            reader.close();
        }
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
            path.clear();
        }
    }
};

Result<void> write_run_record(std::ofstream& out, const Tuple& keys, const Tuple& row)
{
    auto kbytes = serialize_tuple(keys);
    if (!kbytes) return std::unexpected(kbytes.error());
    auto rbytes = serialize_tuple(row);
    if (!rbytes) return std::unexpected(rbytes.error());

    const uint32_t klen = static_cast<uint32_t>(kbytes->size());
    const uint32_t rlen = static_cast<uint32_t>(rbytes->size());
    out.write(reinterpret_cast<const char*>(&klen), sizeof(klen));
    if (klen > 0) {
        out.write(reinterpret_cast<const char*>(kbytes->data()),
                  static_cast<std::streamsize>(klen));
    }
    out.write(reinterpret_cast<const char*>(&rlen), sizeof(rlen));
    if (rlen > 0) {
        out.write(reinterpret_cast<const char*>(rbytes->data()),
                  static_cast<std::streamsize>(rlen));
    }
    if (!out.good()) {
        return make_error(ErrorCode::IOError, "Failed writing external sort run record");
    }
    return {};
}

Result<std::optional<std::pair<Tuple, Tuple>>> read_run_record(std::ifstream& in)
{
    uint32_t klen = 0;
    in.read(reinterpret_cast<char*>(&klen), sizeof(klen));
    if (in.eof() && in.gcount() == 0) {
        return std::nullopt;
    }
    if (!in.good()) {
        return make_error(ErrorCode::IOError, "Failed reading external sort run key length");
    }
    std::vector<std::byte> kbuf(klen);
    if (klen > 0) {
        in.read(reinterpret_cast<char*>(kbuf.data()), static_cast<std::streamsize>(klen));
        if (!in.good()) {
            return make_error(ErrorCode::IOError, "Failed reading external sort run key payload");
        }
    }
    uint32_t rlen = 0;
    in.read(reinterpret_cast<char*>(&rlen), sizeof(rlen));
    if (!in.good()) {
        return make_error(ErrorCode::IOError, "Failed reading external sort run row length");
    }
    std::vector<std::byte> rbuf(rlen);
    if (rlen > 0) {
        in.read(reinterpret_cast<char*>(rbuf.data()), static_cast<std::streamsize>(rlen));
        if (!in.good()) {
            return make_error(ErrorCode::IOError, "Failed reading external sort run row payload");
        }
    }
    auto ktup = deserialize_tuple(kbuf);
    if (!ktup) return std::unexpected(ktup.error());
    auto rtup = deserialize_tuple(rbuf);
    if (!rtup) return std::unexpected(rtup.error());
    return std::make_pair(std::move(*ktup), std::move(*rtup));
}

} // namespace

struct SortExecutor::ExternalMergeState {
    struct HeapItem {
        Tuple keys;
        Tuple row;
        std::size_t run_idx{0};
        uint64_t seq{0};
    };

    struct HeapCompare {
        const std::vector<OrderByItem>* order_by{nullptr};
        bool operator()(const HeapItem& a, const HeapItem& b) const noexcept
        {
            if (order_by != nullptr) {
                for (std::size_t i = 0; i < order_by->size() && i < a.keys.size() && i < b.keys.size(); ++i) {
                    const int cmp = compare_keys(a.keys[i], b.keys[i]);
                    if (cmp != 0) {
                        // priority_queue puts largest on top; return true when a should come AFTER b.
                        return (*order_by)[i].ascending ? (cmp > 0) : (cmp < 0);
                    }
                }
            }
            if (a.run_idx != b.run_idx) {
                return a.run_idx > b.run_idx;
            }
            return a.seq > b.seq;
        }
    };

    std::vector<TempRunFile> runs;
    std::vector<uint64_t> run_seqs;
    std::priority_queue<HeapItem, std::vector<HeapItem>, HeapCompare> heap;

    explicit ExternalMergeState(const std::vector<OrderByItem>* ob)
        : heap(HeapCompare{ob})
    {}
};

SortExecutor::SortExecutor(std::unique_ptr<Executor> child,
                           std::shared_ptr<const TableInfo> schema,
                           const std::vector<OrderByItem>* order_by,
                           const std::vector<Value>* params,
                           const SubqueryEvaluator* subquery_eval,
                           const std::vector<SelectItem>* select_aliases,
                           std::size_t work_mem_bytes,
                           std::filesystem::path temp_dir)
    : child_(std::move(child)),
      schema_(std::move(schema)),
      order_by_(order_by),
      params_(params),
      subquery_eval_(subquery_eval),
      select_aliases_(select_aliases),
      work_mem_bytes_(work_mem_bytes > 0 ? work_mem_bytes : (4 * 1024 * 1024)),
      temp_dir_(std::move(temp_dir))
{}

SortExecutor::~SortExecutor()
{
    cleanup_runs();
}

void SortExecutor::cleanup_runs() noexcept
{
    merge_state_.reset();
}

Result<void> SortExecutor::init()
{
    sorted_rows_.clear();
    cursor_ = 0;
    cleanup_runs();

    if (auto res = child_->init(); !res) {
        return res;
    }

    auto comparator = [this](const auto& a, const auto& b) {
        if (order_by_ == nullptr) return false;
        for (std::size_t i = 0; i < order_by_->size(); ++i) {
            const int cmp = compare_keys(a.second[i], b.second[i]);
            if (cmp != 0) {
                return (*order_by_)[i].ascending ? (cmp < 0) : (cmp > 0);
            }
        }
        return false;
    };

    std::vector<std::pair<Tuple, std::vector<Value>>> keyed_rows;
    std::vector<TempRunFile> spilled_runs;
    std::size_t acc_bytes = 0;

    auto spill_current_run = [&]() -> Result<void> {
        if (keyed_rows.empty()) {
            return {};
        }
        if (order_by_ != nullptr && !order_by_->empty()) {
            std::stable_sort(keyed_rows.begin(), keyed_rows.end(), comparator);
        }
        std::filesystem::path dir = temp_dir_;
        if (dir.empty()) {
            std::error_code ec;
            dir = std::filesystem::temp_directory_path(ec);
        }
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);

        const uint64_t pid = current_process_id();
        const uint64_t seq = g_sort_run_counter.fetch_add(1, std::memory_order_relaxed);
        const std::filesystem::path run_path =
            dir / ("tdb.sort." + std::to_string(pid) + "." + std::to_string(seq) + ".run.tmp");

        TempRunFile rf{};
        rf.path = run_path;
        std::ofstream out(run_path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return make_error(ErrorCode::IOError,
                              "Failed to create external sort run file: " + run_path.string());
        }
        for (const auto& [tup, keys] : keyed_rows) {
            if (auto w = write_run_record(out, keys, tup); !w) {
                out.close();
                rf.remove();
                return w;
            }
        }
        out.flush();
        if (!out.good()) {
            out.close();
            rf.remove();
            return make_error(ErrorCode::IOError, "Failed flushing external sort run file");
        }
        out.close();
        spilled_runs.push_back(std::move(rf));
        keyed_rows.clear();
        acc_bytes = 0;
        return {};
    };

    while (true) {
        auto row = child_->next();
        if (!row) {
            return std::unexpected(row.error());
        }
        if (!row->has_value()) {
            break;
        }
        std::vector<Value> keys;
        if (order_by_ != nullptr) {
            keys.reserve(order_by_->size());
            for (const auto& item : *order_by_) {
                const Expr* target_expr = item.expr.get();
                // Support ORDER BY <select alias> if the identifier matches a SELECT alias.
                if (target_expr != nullptr && select_aliases_ != nullptr) {
                    if (const auto* cr = std::get_if<ColumnRefExpr>(&target_expr->node);
                        cr != nullptr && cr->table_name.empty()) {
                        const std::string lower_ref = to_lower_ascii(cr->column_name);
                        if (!schema_->find_column(cr->column_name).has_value()) {
                            for (const auto& si : *select_aliases_) {
                                if (!si.is_star && si.alias.has_value() &&
                                    to_lower_ascii(*si.alias) == lower_ref && si.expr != nullptr) {
                                    target_expr = si.expr.get();
                                    break;
                                }
                            }
                        }
                    }
                }
                if (target_expr != nullptr) {
                    auto kv = evaluate_expr(*target_expr, schema_.get(), &**row, params_,
                                            subquery_eval_);
                    if (!kv) {
                        return std::unexpected(kv.error());
                    }
                    keys.push_back(std::move(*kv));
                } else {
                    auto idx = schema_->find_column(item.column_name);
                    if (!idx) {
                        return make_error(ErrorCode::SemanticError,
                                          "Unknown ORDER BY column '" + item.column_name + "'");
                    }
                    keys.push_back((**row)[*idx]);
                }
            }
        }
        const std::size_t entry_bytes =
            serialized_tuple_size(**row) + serialized_tuple_size(keys) + 64;
        if (acc_bytes > 0 && acc_bytes + entry_bytes > work_mem_bytes_) {
            if (auto s = spill_current_run(); !s) {
                return s;
            }
        }
        acc_bytes += entry_bytes;
        keyed_rows.emplace_back(std::move(**row), std::move(keys));
    }

    if (spilled_runs.empty()) {
        if (order_by_ != nullptr && !order_by_->empty()) {
            std::stable_sort(keyed_rows.begin(), keyed_rows.end(), comparator);
        }
        sorted_rows_.reserve(keyed_rows.size());
        for (auto& [tup, _] : keyed_rows) {
            sorted_rows_.push_back(std::move(tup));
        }
        return {};
    }

    // Spill remaining in-memory rows as the final run and initialize k-way merge.
    if (!keyed_rows.empty()) {
        if (auto s = spill_current_run(); !s) {
            return s;
        }
    }

    auto state = std::make_unique<ExternalMergeState>(order_by_);
    state->runs = std::move(spilled_runs);
    state->run_seqs.assign(state->runs.size(), 0);
    for (std::size_t i = 0; i < state->runs.size(); ++i) {
        state->runs[i].reader.open(state->runs[i].path, std::ios::binary);
        if (!state->runs[i].reader.is_open()) {
            return make_error(ErrorCode::IOError, "Failed to open external sort run for merge");
        }
        auto first = read_run_record(state->runs[i].reader);
        if (!first) {
            return std::unexpected(first.error());
        }
        if (first->has_value()) {
            state->heap.push(ExternalMergeState::HeapItem{
                std::move((*first)->first), std::move((*first)->second), i, state->run_seqs[i]++});
        }
    }
    merge_state_ = std::move(state);
    return {};
}

Result<std::optional<Tuple>> SortExecutor::next()
{
    if (merge_state_ != nullptr) {
        if (merge_state_->heap.empty()) {
            cleanup_runs();
            return std::nullopt;
        }
        ExternalMergeState::HeapItem top =
            std::move(const_cast<ExternalMergeState::HeapItem&>(merge_state_->heap.top()));
        merge_state_->heap.pop();

        auto nxt = read_run_record(merge_state_->runs[top.run_idx].reader);
        if (!nxt) {
            cleanup_runs();
            return std::unexpected(nxt.error());
        }
        if (nxt->has_value()) {
            merge_state_->heap.push(ExternalMergeState::HeapItem{
                std::move((*nxt)->first), std::move((*nxt)->second), top.run_idx,
                merge_state_->run_seqs[top.run_idx]++});
        }
        return std::move(top.row);
    }

    if (cursor_ >= sorted_rows_.size()) {
        return std::nullopt;
    }
    return std::move(sorted_rows_[cursor_++]);
}

// ---- LimitExecutor ----

LimitExecutor::LimitExecutor(std::unique_ptr<Executor> child, std::optional<uint64_t> limit,
                             uint64_t offset)
    : child_(std::move(child)), limit_(limit), offset_(offset)
{}

Result<void> LimitExecutor::init()
{
    skipped_ = 0;
    emitted_ = 0;
    return child_->init();
}

Result<std::optional<Tuple>> LimitExecutor::next()
{
    Tuple row;
    auto ok = next_into(row);
    if (!ok) return std::unexpected(ok.error());
    if (!*ok) return std::nullopt;
    return row;
}

Result<bool> LimitExecutor::next_into(Tuple& out)
{
    if (limit_.has_value() && emitted_ >= *limit_) {
        return false;
    }
    while (skipped_ < offset_) {
        auto ok = child_->next_into(out);
        if (!ok || !*ok) {
            return ok;
        }
        ++skipped_;
    }
    auto ok = child_->next_into(out);
    if (!ok || !*ok) {
        return ok;
    }
    ++emitted_;
    return true;
}

// ---- MaterializedScanExecutor ----

MaterializedScanExecutor::MaterializedScanExecutor(std::vector<std::string> columns,
                                                   std::vector<Tuple> rows)
    : columns_(std::move(columns)), rows_(std::move(rows))
{}

Result<void> MaterializedScanExecutor::init()
{
    cursor_ = 0;
    return {};
}

Result<std::optional<Tuple>> MaterializedScanExecutor::next()
{
    if (cursor_ >= rows_.size()) {
        return std::nullopt;
    }
    return rows_[cursor_++];
}

// ---- DistinctExecutor ----

DistinctExecutor::DistinctExecutor(std::unique_ptr<Executor> child) : child_(std::move(child)) {}

Result<void> DistinctExecutor::init()
{
    unique_rows_.clear();
    cursor_ = 0;
    if (auto r = child_->init(); !r) {
        return r;
    }
    std::unordered_set<std::string> seen;
    while (true) {
        auto row = child_->next();
        if (!row) return std::unexpected(row.error());
        if (!row->has_value()) break;
        std::string key = serialize_tuple_key(**row);
        if (seen.insert(std::move(key)).second) {
            unique_rows_.push_back(std::move(**row));
        }
    }
    return {};
}

Result<std::optional<Tuple>> DistinctExecutor::next()
{
    if (cursor_ >= unique_rows_.size()) {
        return std::nullopt;
    }
    return std::move(unique_rows_[cursor_++]);
}

// ---- SetOpExecutor ----

SetOpExecutor::SetOpExecutor(SetOpKind op, std::unique_ptr<Executor> left,
                             std::unique_ptr<Executor> right)
    : op_(op), left_(std::move(left)), right_(std::move(right))
{}

Result<void> SetOpExecutor::init()
{
    rows_.clear();
    cursor_ = 0;
    if (auto r = left_->init(); !r) return r;
    if (auto r = right_->init(); !r) return r;

    columns_ = left_->output_columns();
    if (columns_.size() != right_->output_columns().size()) {
        return make_error(ErrorCode::SemanticError,
                          "Set operation branches must return the same number of columns (" +
                              std::to_string(columns_.size()) + " vs " +
                              std::to_string(right_->output_columns().size()) + ")");
    }

    auto read_all = [](Executor& exec, std::vector<Tuple>& out) -> Result<void> {
        while (true) {
            auto r = exec.next();
            if (!r) return std::unexpected(r.error());
            if (!r->has_value()) break;
            out.push_back(std::move(**r));
        }
        return {};
    };

    if (op_ == SetOpKind::UNION_ALL) {
        if (auto r = read_all(*left_, rows_); !r) return r;
        if (auto r = read_all(*right_, rows_); !r) return r;
        return {};
    }

    if (op_ == SetOpKind::UNION) {
        std::unordered_set<std::string> seen;
        auto drain = [&](Executor& exec) -> Result<void> {
            while (true) {
                auto r = exec.next();
                if (!r) return std::unexpected(r.error());
                if (!r->has_value()) break;
                std::string key = serialize_tuple_key(**r);
                if (seen.insert(std::move(key)).second) {
                    rows_.push_back(std::move(**r));
                }
            }
            return {};
        };
        if (auto r = drain(*left_); !r) return r;
        if (auto r = drain(*right_); !r) return r;
        return {};
    }

    if (op_ == SetOpKind::INTERSECT || op_ == SetOpKind::EXCEPT) {
        std::unordered_set<std::string> right_set;
        while (true) {
            auto r = right_->next();
            if (!r) return std::unexpected(r.error());
            if (!r->has_value()) break;
            right_set.insert(serialize_tuple_key(**r));
        }
        std::unordered_set<std::string> emitted;
        while (true) {
            auto r = left_->next();
            if (!r) return std::unexpected(r.error());
            if (!r->has_value()) break;
            std::string key = serialize_tuple_key(**r);
            const bool in_right = right_set.contains(key);
            const bool want = (op_ == SetOpKind::INTERSECT) ? in_right : !in_right;
            if (want && emitted.insert(std::move(key)).second) {
                rows_.push_back(std::move(**r));
            }
        }
        return {};
    }

    // INTERSECT_ALL / EXCEPT_ALL: multiset semantics.
    std::unordered_map<std::string, std::size_t> right_counts;
    while (true) {
        auto r = right_->next();
        if (!r) return std::unexpected(r.error());
        if (!r->has_value()) break;
        right_counts[serialize_tuple_key(**r)]++;
    }
    while (true) {
        auto r = left_->next();
        if (!r) return std::unexpected(r.error());
        if (!r->has_value()) break;
        std::string key = serialize_tuple_key(**r);
        auto it = right_counts.find(key);
        if (op_ == SetOpKind::INTERSECT_ALL) {
            if (it != right_counts.end() && it->second > 0) {
                --it->second;
                rows_.push_back(std::move(**r));
            }
        } else {
            if (it != right_counts.end() && it->second > 0) {
                --it->second;
            } else {
                rows_.push_back(std::move(**r));
            }
        }
    }
    return {};
}

Result<std::optional<Tuple>> SetOpExecutor::next()
{
    if (cursor_ >= rows_.size()) {
        return std::nullopt;
    }
    return std::move(rows_[cursor_++]);
}

// ---- NestedLoopJoinExecutor ----

NestedLoopJoinExecutor::NestedLoopJoinExecutor(std::unique_ptr<Executor> left,
                                               std::unique_ptr<Executor> right, JoinType join_type,
                                               std::shared_ptr<const TableInfo> combined_schema,
                                               std::size_t left_col_count,
                                               std::size_t right_col_count,
                                               const Expr* on_condition,
                                               const std::vector<Value>* params,
                                               const SubqueryEvaluator* subquery_eval)
    : left_(std::move(left)),
      right_(std::move(right)),
      join_type_(join_type),
      combined_schema_(std::move(combined_schema)),
      left_col_count_(left_col_count),
      right_col_count_(right_col_count),
      on_condition_(on_condition),
      params_(params),
      subquery_eval_(subquery_eval)
{
    for (const auto& col : combined_schema_->columns) {
        columns_.push_back(col.name);
    }
}

Result<void> NestedLoopJoinExecutor::init()
{
    output_rows_.clear();
    cursor_ = 0;
    if (auto r = left_->init(); !r) return r;
    if (auto r = right_->init(); !r) return r;

    std::vector<Tuple> left_rows;
    while (true) {
        auto row = left_->next();
        if (!row) return std::unexpected(row.error());
        if (!row->has_value()) break;
        left_rows.push_back(std::move(**row));
    }
    std::vector<Tuple> right_rows;
    while (true) {
        auto row = right_->next();
        if (!row) return std::unexpected(row.error());
        if (!row->has_value()) break;
        right_rows.push_back(std::move(**row));
    }

    std::vector<bool> right_matched(right_rows.size(), false);
    for (const auto& lr : left_rows) {
        bool any_left_match = false;
        for (std::size_t ri = 0; ri < right_rows.size(); ++ri) {
            Tuple combined;
            combined.reserve(left_col_count_ + right_col_count_);
            combined.insert(combined.end(), lr.begin(), lr.end());
            combined.insert(combined.end(), right_rows[ri].begin(), right_rows[ri].end());

            bool matched = true;
            if (on_condition_ != nullptr) {
                auto v = evaluate_expr(*on_condition_, combined_schema_.get(), &combined, params_,
                                       subquery_eval_);
                if (!v) return std::unexpected(v.error());
                const auto* b = std::get_if<bool>(&*v);
                matched = (b != nullptr && *b);
            }
            if (matched) {
                any_left_match = true;
                right_matched[ri] = true;
                output_rows_.push_back(std::move(combined));
            }
        }
        if (join_type_ == JoinType::LEFT && !any_left_match) {
            Tuple combined;
            combined.reserve(left_col_count_ + right_col_count_);
            combined.insert(combined.end(), lr.begin(), lr.end());
            combined.resize(left_col_count_ + right_col_count_, Value{std::monostate{}});
            output_rows_.push_back(std::move(combined));
        }
    }

    if (join_type_ == JoinType::RIGHT) {
        for (std::size_t ri = 0; ri < right_rows.size(); ++ri) {
            if (!right_matched[ri]) {
                Tuple combined(left_col_count_, Value{std::monostate{}});
                combined.insert(combined.end(), right_rows[ri].begin(), right_rows[ri].end());
                output_rows_.push_back(std::move(combined));
            }
        }
    }
    return {};
}

Result<std::optional<Tuple>> NestedLoopJoinExecutor::next()
{
    if (cursor_ >= output_rows_.size()) {
        return std::nullopt;
    }
    return std::move(output_rows_[cursor_++]);
}

// ---- HashJoinExecutor ----

HashJoinExecutor::HashJoinExecutor(std::unique_ptr<Executor> left, std::unique_ptr<Executor> right,
                                   JoinType join_type,
                                   std::shared_ptr<const TableInfo> left_schema,
                                   std::shared_ptr<const TableInfo> right_schema,
                                   std::shared_ptr<const TableInfo> combined_schema,
                                   const Expr* left_key_expr, const Expr* right_key_expr,
                                   const Expr* residual_on, const std::vector<Value>* params,
                                   const SubqueryEvaluator* subquery_eval,
                                   bool swap_build_probe)
    : left_(std::move(left)),
      right_(std::move(right)),
      join_type_(join_type),
      left_schema_(std::move(left_schema)),
      right_schema_(std::move(right_schema)),
      combined_schema_(std::move(combined_schema)),
      left_key_expr_(left_key_expr),
      right_key_expr_(right_key_expr),
      residual_on_(residual_on),
      params_(params),
      subquery_eval_(subquery_eval),
      swap_build_probe_(swap_build_probe && join_type == JoinType::INNER)
{
    for (const auto& col : combined_schema_->columns) {
        columns_.push_back(col.name);
    }
}

Result<void> HashJoinExecutor::init()
{
    output_rows_.clear();
    cursor_ = 0;
    if (auto r = left_->init(); !r) return r;
    if (auto r = right_->init(); !r) return r;

    const std::size_t left_cols = left_schema_->columns.size();
    const std::size_t right_cols = right_schema_->columns.size();

    if (swap_build_probe_) {
        // Build hash table on smaller left input (INNER JOIN only).
        std::vector<Tuple> left_rows;
        std::unordered_map<std::string, std::vector<std::size_t>> hash_table;
        while (true) {
            auto row = left_->next();
            if (!row) return std::unexpected(row.error());
            if (!row->has_value()) break;
            auto lk =
                evaluate_expr(*left_key_expr_, left_schema_.get(), &**row, params_, subquery_eval_);
            if (!lk) return std::unexpected(lk.error());
            const std::size_t lidx = left_rows.size();
            left_rows.push_back(std::move(**row));
            if (!is_null(*lk)) {
                hash_table[serialize_value_key(*lk)].push_back(lidx);
            }
        }

        // Probe with right input, keeping output column order [left..., right...].
        while (true) {
            auto row = right_->next();
            if (!row) return std::unexpected(row.error());
            if (!row->has_value()) break;
            auto rk = evaluate_expr(*right_key_expr_, right_schema_.get(), &**row, params_,
                                    subquery_eval_);
            if (!rk) return std::unexpected(rk.error());
            if (is_null(*rk)) continue;
            auto it = hash_table.find(serialize_value_key(*rk));
            if (it == hash_table.end()) continue;
            for (std::size_t li : it->second) {
                Tuple combined;
                combined.reserve(left_cols + right_cols);
                combined.insert(combined.end(), left_rows[li].begin(), left_rows[li].end());
                combined.insert(combined.end(), (*row)->begin(), (*row)->end());

                bool ok = true;
                if (residual_on_ != nullptr) {
                    auto v = evaluate_expr(*residual_on_, combined_schema_.get(), &combined,
                                           params_, subquery_eval_);
                    if (!v) return std::unexpected(v.error());
                    const auto* b = std::get_if<bool>(&*v);
                    ok = (b != nullptr && *b);
                }
                if (ok) {
                    output_rows_.push_back(std::move(combined));
                }
            }
        }
        return {};
    }

    // Build hash table on right input.
    std::vector<Tuple> right_rows;
    std::unordered_map<std::string, std::vector<std::size_t>> hash_table;
    while (true) {
        auto row = right_->next();
        if (!row) return std::unexpected(row.error());
        if (!row->has_value()) break;
        auto rk =
            evaluate_expr(*right_key_expr_, right_schema_.get(), &**row, params_, subquery_eval_);
        if (!rk) return std::unexpected(rk.error());
        const std::size_t ridx = right_rows.size();
        right_rows.push_back(std::move(**row));
        if (!is_null(*rk)) {
            hash_table[serialize_value_key(*rk)].push_back(ridx);
        }
    }

    std::vector<bool> right_matched(right_rows.size(), false);

    // Probe with left input.
    while (true) {
        auto row = left_->next();
        if (!row) return std::unexpected(row.error());
        if (!row->has_value()) break;

        auto lk =
            evaluate_expr(*left_key_expr_, left_schema_.get(), &**row, params_, subquery_eval_);
        if (!lk) return std::unexpected(lk.error());

        bool any_left_match = false;
        if (!is_null(*lk)) {
            auto it = hash_table.find(serialize_value_key(*lk));
            if (it != hash_table.end()) {
                for (std::size_t ri : it->second) {
                    Tuple combined;
                    combined.reserve(left_cols + right_cols);
                    combined.insert(combined.end(), (*row)->begin(), (*row)->end());
                    combined.insert(combined.end(), right_rows[ri].begin(), right_rows[ri].end());

                    bool ok = true;
                    if (residual_on_ != nullptr) {
                        auto v = evaluate_expr(*residual_on_, combined_schema_.get(), &combined,
                                               params_, subquery_eval_);
                        if (!v) return std::unexpected(v.error());
                        const auto* b = std::get_if<bool>(&*v);
                        ok = (b != nullptr && *b);
                    }
                    if (ok) {
                        any_left_match = true;
                        right_matched[ri] = true;
                        output_rows_.push_back(std::move(combined));
                    }
                }
            }
        }
        if (join_type_ == JoinType::LEFT && !any_left_match) {
            Tuple combined;
            combined.reserve(left_cols + right_cols);
            combined.insert(combined.end(), (*row)->begin(), (*row)->end());
            combined.resize(left_cols + right_cols, Value{std::monostate{}});
            output_rows_.push_back(std::move(combined));
        }
    }

    if (join_type_ == JoinType::RIGHT) {
        for (std::size_t ri = 0; ri < right_rows.size(); ++ri) {
            if (!right_matched[ri]) {
                Tuple combined(left_cols, Value{std::monostate{}});
                combined.insert(combined.end(), right_rows[ri].begin(), right_rows[ri].end());
                output_rows_.push_back(std::move(combined));
            }
        }
    }
    return {};
}

Result<std::optional<Tuple>> HashJoinExecutor::next()
{
    if (cursor_ >= output_rows_.size()) {
        return std::nullopt;
    }
    return std::move(output_rows_[cursor_++]);
}

// ---- HashAggregateExecutor ----

namespace {

struct AggState {
    int64_t count{0};
    double sum_double{0.0};
    int64_t sum_int{0};
    NumericValue sum_numeric{};
    bool has_numeric{false};
    bool has_double{false};
    bool has_value{false};
    Value minmax{std::monostate{}};
    std::unordered_set<std::string> distinct_seen;
};

} // namespace

HashAggregateExecutor::HashAggregateExecutor(std::unique_ptr<Executor> child,
                                             std::shared_ptr<const TableInfo> input_schema,
                                             const std::vector<ExprPtr>* group_by,
                                             std::vector<const FunctionCallExpr*> aggregates,
                                             const Expr* having_clause,
                                             const std::vector<Value>* params,
                                             const SubqueryEvaluator* subquery_eval)
    : child_(std::move(child)),
      input_schema_(std::move(input_schema)),
      group_by_(group_by),
      aggregates_(std::move(aggregates)),
      having_clause_(having_clause),
      params_(params),
      subquery_eval_(subquery_eval)
{
    output_schema_ = std::make_shared<TableInfo>();
    output_schema_->name = input_schema_ ? input_schema_->name : "";
    if (group_by_ != nullptr) {
        for (const auto& gb : *group_by_) {
            ColumnDef cd{};
            if (const auto* cr = std::get_if<ColumnRefExpr>(&gb->node)) {
                cd.name = cr->column_name;
                cd.table_qualifier = cr->table_name;
            } else {
                cd.name = expr_display_name(*gb);
            }
            columns_.push_back(cd.name);
            output_schema_->columns.push_back(std::move(cd));
        }
    }
    for (const FunctionCallExpr* fn : aggregates_) {
        std::string agg_name = fn->name + "(";
        if (fn->is_star) {
            agg_name += "*";
        } else {
            if (fn->distinct) agg_name += "distinct ";
            for (std::size_t i = 0; i < fn->args.size(); ++i) {
                if (i > 0) agg_name += ",";
                agg_name += expr_display_name(*fn->args[i]);
            }
        }
        agg_name.push_back(')');
        ColumnDef cd{};
        cd.name = agg_name;
        columns_.push_back(agg_name);
        output_schema_->columns.push_back(std::move(cd));
    }
}

Result<void> HashAggregateExecutor::init()
{
    output_rows_.clear();
    cursor_ = 0;
    if (auto r = child_->init(); !r) return r;

    const std::size_t num_groups_cols = group_by_ ? group_by_->size() : 0;
    const std::size_t num_aggs = aggregates_.size();

    std::vector<Tuple> group_keys_order;
    std::vector<std::vector<AggState>> group_states;
    std::unordered_map<std::string, std::size_t> group_index;

    auto ensure_group = [&](const Tuple& gk) -> std::size_t {
        std::string key = serialize_tuple_key(gk);
        auto it = group_index.find(key);
        if (it != group_index.end()) {
            return it->second;
        }
        const std::size_t idx = group_keys_order.size();
        group_index.emplace(std::move(key), idx);
        group_keys_order.push_back(gk);
        group_states.emplace_back(num_aggs);
        return idx;
    };

    while (true) {
        auto row = child_->next();
        if (!row) return std::unexpected(row.error());
        if (!row->has_value()) break;

        Tuple gk;
        gk.reserve(num_groups_cols);
        if (group_by_ != nullptr) {
            for (const auto& gexpr : *group_by_) {
                auto gv =
                    evaluate_expr(*gexpr, input_schema_.get(), &**row, params_, subquery_eval_);
                if (!gv) return std::unexpected(gv.error());
                gk.push_back(std::move(*gv));
            }
        }
        const std::size_t gidx = ensure_group(gk);
        auto& states = group_states[gidx];

        for (std::size_t ai = 0; ai < num_aggs; ++ai) {
            const FunctionCallExpr* fn = aggregates_[ai];
            AggState& st = states[ai];
            if (fn->name == "count" && fn->is_star) {
                ++st.count;
                continue;
            }
            if (fn->args.size() != 1) {
                return make_error(ErrorCode::SemanticError,
                                  fn->name + "() expects exactly 1 argument");
            }
            auto val = evaluate_expr(*fn->args[0], input_schema_.get(), &**row, params_,
                                     subquery_eval_);
            if (!val) return std::unexpected(val.error());
            if (is_null(*val)) continue;

            if (fn->distinct) {
                std::string vk = serialize_value_key(*val);
                if (!st.distinct_seen.insert(std::move(vk)).second) {
                    continue;
                }
            }

            if (fn->name == "count") {
                ++st.count;
            } else if (fn->name == "sum" || fn->name == "avg") {
                if (const auto* iv = std::get_if<int64_t>(&*val)) {
                    if (fn->name == "sum") {
                        int64_t next_sum = 0;
                        if (checked_add(st.sum_int, *iv, next_sum)) {
                            return make_error(ErrorCode::InvalidArgument,
                                              "Integer overflow in SUM()");
                        }
                        st.sum_int = next_sum;
                    } else {
                        st.sum_int += *iv;
                    }
                    st.sum_double += static_cast<double>(*iv);
                } else if (const auto* dv = std::get_if<double>(&*val)) {
                    st.has_double = true;
                    st.sum_double += *dv;
                } else if (const auto* nv = std::get_if<NumericValue>(&*val)) {
                    if (!st.has_numeric) {
                        st.sum_numeric = *nv;
                        st.has_numeric = true;
                    } else {
                        auto next_n = numeric_add(st.sum_numeric, *nv);
                        if (!next_n.has_value()) {
                            return make_error(ErrorCode::InvalidArgument,
                                              "NUMERIC overflow in " + fn->name + "()");
                        }
                        st.sum_numeric = *next_n;
                    }
                    st.sum_double += numeric_to_double(*nv);
                } else {
                    return make_error(ErrorCode::SemanticError,
                                      fn->name + "() requires numeric argument");
                }
                ++st.count;
                st.has_value = true;
            } else if (fn->name == "min") {
                if (!st.has_value || compare_keys(*val, st.minmax) < 0) {
                    st.minmax = *val;
                    st.has_value = true;
                }
            } else if (fn->name == "max") {
                if (!st.has_value || compare_keys(*val, st.minmax) > 0) {
                    st.minmax = *val;
                    st.has_value = true;
                }
            }
        }
    }

    // Global aggregate with 0 input rows still emits 1 row (e.g., COUNT(*) = 0, SUM = NULL).
    if (group_keys_order.empty() && num_groups_cols == 0 && num_aggs > 0) {
        (void)ensure_group(Tuple{});
    }

    for (std::size_t gi = 0; gi < group_keys_order.size(); ++gi) {
        Tuple out = group_keys_order[gi];
        out.reserve(num_groups_cols + num_aggs);
        const auto& states = group_states[gi];
        for (std::size_t ai = 0; ai < num_aggs; ++ai) {
            const FunctionCallExpr* fn = aggregates_[ai];
            const AggState& st = states[ai];
            if (fn->name == "count") {
                out.emplace_back(st.count);
            } else if (fn->name == "sum") {
                if (!st.has_value) {
                    out.emplace_back(std::monostate{});
                } else if (st.has_numeric) {
                    out.emplace_back(st.sum_numeric);
                } else if (st.has_double) {
                    out.emplace_back(st.sum_double);
                } else {
                    out.emplace_back(st.sum_int);
                }
            } else if (fn->name == "avg") {
                if (!st.has_value || st.count == 0) {
                    out.emplace_back(std::monostate{});
                } else if (st.has_numeric) {
                    auto cnt_n = parse_numeric(std::to_string(st.count));
                    auto avg_n = cnt_n ? numeric_div(st.sum_numeric, *cnt_n) : std::nullopt;
                    out.emplace_back(avg_n ? Value{*avg_n}
                                           : Value{st.sum_double / static_cast<double>(st.count)});
                } else {
                    out.emplace_back(st.sum_double / static_cast<double>(st.count));
                }
            } else if (fn->name == "min" || fn->name == "max") {
                out.push_back(st.has_value ? st.minmax : Value{std::monostate{}});
            }
        }

        if (having_clause_ != nullptr) {
            auto hv =
                evaluate_expr(*having_clause_, output_schema_.get(), &out, params_, subquery_eval_);
            if (!hv) return std::unexpected(hv.error());
            const auto* b = std::get_if<bool>(&*hv);
            if (b == nullptr || !*b) {
                continue;
            }
        }
        output_rows_.push_back(std::move(out));
    }
    return {};
}

Result<std::optional<Tuple>> HashAggregateExecutor::next()
{
    if (cursor_ >= output_rows_.size()) {
        return std::nullopt;
    }
    return std::move(output_rows_[cursor_++]);
}

// ---- WindowExecutor ----

namespace {

std::string window_spec_key(const WindowSpec& spec)
{
    std::string key = "P(";
    for (std::size_t i = 0; i < spec.partition_by.size(); ++i) {
        if (i > 0) key.push_back(',');
        key += spec.partition_by[i] ? expr_display_name(*spec.partition_by[i]) : "";
    }
    key += ")|O(";
    for (std::size_t i = 0; i < spec.order_by.size(); ++i) {
        if (i > 0) key.push_back(',');
        const auto& ob = spec.order_by[i];
        key += ob.expr ? expr_display_name(*ob.expr) : ob.column_name;
        key += ob.ascending ? ":A" : ":D";
    }
    key.push_back(')');
    return key;
}

int compare_win_order_keys(const std::vector<Value>& a, const std::vector<Value>& b,
                           const std::vector<OrderByItem>& order_by)
{
    for (std::size_t i = 0; i < order_by.size(); ++i) {
        const bool an = is_null(a[i]);
        const bool bn = is_null(b[i]);
        if (an && bn) continue;
        if (an != bn) {
            return an ? -1 : 1; // NULLS FIRST matches SortExecutor
        }
        auto cmp = compare_values(a[i], b[i]);
        if (cmp.has_value() && *cmp != 0) {
            return order_by[i].ascending ? *cmp : -(*cmp);
        }
    }
    return 0;
}

bool win_order_keys_equal(const std::vector<Value>& a, const std::vector<Value>& b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const bool an = is_null(a[i]);
        const bool bn = is_null(b[i]);
        if (an && bn) continue;
        if (an != bn) return false;
        auto cmp = compare_values(a[i], b[i]);
        if (!cmp.has_value() || *cmp != 0) return false;
    }
    return true;
}

Result<void> win_agg_accumulate(AggState& st, const std::string& fn_name, const Value& v,
                                bool is_star)
{
    if (fn_name == "count") {
        if (is_star || !is_null(v)) {
            ++st.count;
        }
        return {};
    }
    if (is_null(v)) {
        return {};
    }
    if (fn_name == "sum" || fn_name == "avg") {
        if (const auto* iv = std::get_if<int64_t>(&v)) {
            if (st.has_double) {
                st.sum_double += static_cast<double>(*iv);
            } else {
                int64_t next_sum = 0;
                if (checked_add(st.sum_int, *iv, next_sum)) {
                    return make_error(ErrorCode::InvalidArgument,
                                      "Integer overflow in window " + fn_name + "()");
                }
                st.sum_int = next_sum;
            }
            ++st.count;
            st.has_value = true;
            return {};
        }
        if (const auto* dv = std::get_if<double>(&v)) {
            if (!st.has_double) {
                st.sum_double = static_cast<double>(st.sum_int);
                st.has_double = true;
            }
            st.sum_double += *dv;
            ++st.count;
            st.has_value = true;
            return {};
        }
        return make_error(ErrorCode::SemanticError,
                          "Window " + fn_name + "() requires numeric argument");
    }
    if (fn_name == "min" || fn_name == "max") {
        if (!st.has_value) {
            st.minmax = v;
            st.has_value = true;
            return {};
        }
        auto cmp = compare_values(v, st.minmax);
        if (!cmp) {
            return make_error(ErrorCode::SemanticError,
                              "Incompatible types in window " + fn_name + "()");
        }
        if ((fn_name == "min" && *cmp < 0) || (fn_name == "max" && *cmp > 0)) {
            st.minmax = v;
        }
        return {};
    }
    return {};
}

Value win_agg_finalize(const AggState& st, const std::string& fn_name)
{
    if (fn_name == "count") {
        return Value{st.count};
    }
    if (!st.has_value) {
        return Value{std::monostate{}};
    }
    if (fn_name == "sum") {
        return st.has_double ? Value{st.sum_double} : Value{st.sum_int};
    }
    if (fn_name == "avg") {
        const double total = st.has_double ? st.sum_double : static_cast<double>(st.sum_int);
        return Value{total / static_cast<double>(st.count)};
    }
    return st.minmax;
}

} // namespace

WindowExecutor::WindowExecutor(std::unique_ptr<Executor> child,
                               std::shared_ptr<const TableInfo> input_schema,
                               std::vector<const Expr*> window_exprs,
                               const std::vector<Value>* params,
                               const SubqueryEvaluator* subquery_eval)
    : child_(std::move(child)),
      input_schema_(std::move(input_schema)),
      window_exprs_(std::move(window_exprs)),
      params_(params),
      subquery_eval_(subquery_eval)
{
    output_schema_ = std::make_shared<TableInfo>();
    if (input_schema_ != nullptr) {
        output_schema_->name = input_schema_->name;
        output_schema_->columns = input_schema_->columns;
        for (const auto& c : input_schema_->columns) {
            columns_.push_back(c.name);
        }
    }
    for (const Expr* wexpr : window_exprs_) {
        const std::string cname = expr_display_name(*wexpr);
        ColumnDef cd{};
        cd.name = cname;
        output_schema_->columns.push_back(std::move(cd));
        columns_.push_back(cname);
    }
}

Result<void> WindowExecutor::init()
{
    output_rows_.clear();
    cursor_ = 0;
    if (auto r = child_->init(); !r) return r;

    const std::size_t base_col_count = input_schema_ ? input_schema_->columns.size() : 0;
    const std::size_t win_count = window_exprs_.size();

    std::vector<Tuple> input_rows;
    while (true) {
        auto row = child_->next();
        if (!row) return std::unexpected(row.error());
        if (!row->has_value()) break;
        input_rows.push_back(std::move(**row));
    }
    const std::size_t n_rows = input_rows.size();
    output_rows_.resize(n_rows);
    for (std::size_t i = 0; i < n_rows; ++i) {
        output_rows_[i] = input_rows[i];
        output_rows_[i].resize(base_col_count + win_count, Value{std::monostate{}});
    }
    if (n_rows == 0 || win_count == 0) {
        return {};
    }

    // Group window expressions by identical (partition_by, order_by) spec.
    std::vector<std::size_t> spec_group_order;
    std::unordered_map<std::string, std::vector<std::size_t>> spec_groups;
    std::vector<std::string> group_keys;
    for (std::size_t wi = 0; wi < win_count; ++wi) {
        const auto& fn = std::get<FunctionCallExpr>(window_exprs_[wi]->node);
        const std::string skey = window_spec_key(*fn.window_spec);
        auto [it, inserted] = spec_groups.try_emplace(skey);
        if (inserted) {
            group_keys.push_back(skey);
            spec_group_order.push_back(wi);
        }
        it->second.push_back(wi);
    }

    for (std::size_t gi = 0; gi < group_keys.size(); ++gi) {
        const auto& wi_list = spec_groups[group_keys[gi]];
        const auto& rep_fn = std::get<FunctionCallExpr>(window_exprs_[spec_group_order[gi]]->node);
        const WindowSpec& spec = *rep_fn.window_spec;

        // Partition rows (preserving input order within each partition).
        std::unordered_map<std::string, std::vector<std::size_t>> partitions;
        std::vector<std::string> part_keys_order;
        for (std::size_t ri = 0; ri < n_rows; ++ri) {
            std::string pkey;
            if (!spec.partition_by.empty()) {
                Tuple ptup;
                ptup.reserve(spec.partition_by.size());
                for (const auto& pe : spec.partition_by) {
                    auto pv = evaluate_expr(*pe, input_schema_.get(), &input_rows[ri], params_,
                                            subquery_eval_);
                    if (!pv) return std::unexpected(pv.error());
                    ptup.push_back(std::move(*pv));
                }
                pkey = serialize_tuple_key(ptup);
            }
            auto [pit, inserted] = partitions.try_emplace(pkey);
            if (inserted) {
                part_keys_order.push_back(std::move(pkey));
            }
            pit->second.push_back(ri);
        }

        for (const auto& pk : part_keys_order) {
            auto& pidx = partitions[pk];
            const std::size_t pn = pidx.size();

            // Pre-evaluate ORDER BY keys and stable-sort partition if ORDER BY is present.
            std::vector<std::vector<Value>> sort_keys;
            if (!spec.order_by.empty()) {
                sort_keys.resize(n_rows);
                for (std::size_t ri : pidx) {
                    sort_keys[ri].reserve(spec.order_by.size());
                    for (const auto& ob : spec.order_by) {
                        if (ob.expr != nullptr) {
                            auto ov = evaluate_expr(*ob.expr, input_schema_.get(), &input_rows[ri],
                                                    params_, subquery_eval_);
                            if (!ov) return std::unexpected(ov.error());
                            sort_keys[ri].push_back(std::move(*ov));
                        } else if (input_schema_ != nullptr) {
                            auto ci = input_schema_->find_column(ob.column_name);
                            if (!ci || *ci >= input_rows[ri].size()) {
                                return make_error(ErrorCode::SemanticError,
                                                  "Unknown ORDER BY column in window: " +
                                                      ob.column_name);
                            }
                            sort_keys[ri].push_back(input_rows[ri][*ci]);
                        }
                    }
                }
                std::stable_sort(pidx.begin(), pidx.end(), [&](std::size_t a, std::size_t b) {
                    return compare_win_order_keys(sort_keys[a], sort_keys[b], spec.order_by) < 0;
                });
            }

            // Compute peer-group bounds once for the partition.
            std::vector<std::pair<std::size_t, std::size_t>> peer_groups;
            if (spec.order_by.empty()) {
                peer_groups.emplace_back(0, pn);
            } else {
                std::size_t gs = 0;
                while (gs < pn) {
                    std::size_t ge = gs + 1;
                    while (ge < pn &&
                           win_order_keys_equal(sort_keys[pidx[gs]], sort_keys[pidx[ge]])) {
                        ++ge;
                    }
                    peer_groups.emplace_back(gs, ge);
                    gs = ge;
                }
            }

            // Evaluate each window function in this spec group over the partition.
            for (std::size_t wi : wi_list) {
                const auto& fn = std::get<FunctionCallExpr>(window_exprs_[wi]->node);
                const std::size_t out_col = base_col_count + wi;

                if (fn.name == "row_number") {
                    for (std::size_t pos = 0; pos < pn; ++pos) {
                        output_rows_[pidx[pos]][out_col] = Value{static_cast<int64_t>(pos + 1)};
                    }
                } else if (fn.name == "rank") {
                    for (const auto& [gs, ge] : peer_groups) {
                        const int64_t r = spec.order_by.empty() ? 1 : static_cast<int64_t>(gs + 1);
                        for (std::size_t pos = gs; pos < ge; ++pos) {
                            output_rows_[pidx[pos]][out_col] = Value{r};
                        }
                    }
                } else if (fn.name == "dense_rank") {
                    int64_t dr = 1;
                    for (const auto& [gs, ge] : peer_groups) {
                        for (std::size_t pos = gs; pos < ge; ++pos) {
                            output_rows_[pidx[pos]][out_col] = Value{dr};
                        }
                        if (!spec.order_by.empty()) {
                            ++dr;
                        }
                    }
                } else if (fn.name == "lag" || fn.name == "lead") {
                    if (fn.args.empty()) {
                        return make_error(ErrorCode::SemanticError,
                                          fn.name + "() requires at least 1 argument");
                    }
                    const bool is_lag = (fn.name == "lag");
                    for (std::size_t pos = 0; pos < pn; ++pos) {
                        int64_t offset = 1;
                        if (fn.args.size() >= 2) {
                            auto offv = evaluate_expr(*fn.args[1], input_schema_.get(),
                                                      &input_rows[pidx[pos]], params_,
                                                      subquery_eval_);
                            if (!offv) return std::unexpected(offv.error());
                            if (const auto* iv = std::get_if<int64_t>(&*offv)) {
                                offset = *iv;
                            } else {
                                return make_error(ErrorCode::SemanticError,
                                                  fn.name + "() offset must be an integer");
                            }
                        }
                        if (offset < 0) {
                            return make_error(ErrorCode::SemanticError,
                                              fn.name + "() offset cannot be negative");
                        }
                        const int64_t target =
                            is_lag ? (static_cast<int64_t>(pos) - offset)
                                   : (static_cast<int64_t>(pos) + offset);
                        if (target >= 0 && static_cast<std::size_t>(target) < pn) {
                            auto val = evaluate_expr(
                                *fn.args[0], input_schema_.get(),
                                &input_rows[pidx[static_cast<std::size_t>(target)]], params_,
                                subquery_eval_);
                            if (!val) return std::unexpected(val.error());
                            output_rows_[pidx[pos]][out_col] = std::move(*val);
                        } else if (fn.args.size() >= 3) {
                            auto defv = evaluate_expr(*fn.args[2], input_schema_.get(),
                                                      &input_rows[pidx[pos]], params_,
                                                      subquery_eval_);
                            if (!defv) return std::unexpected(defv.error());
                            output_rows_[pidx[pos]][out_col] = std::move(*defv);
                        } else {
                            output_rows_[pidx[pos]][out_col] = Value{std::monostate{}};
                        }
                    }
                } else if (fn.name == "first_value") {
                    if (fn.args.size() != 1) {
                        return make_error(ErrorCode::SemanticError,
                                          "first_value() requires 1 argument");
                    }
                    auto fv = evaluate_expr(*fn.args[0], input_schema_.get(), &input_rows[pidx[0]],
                                            params_, subquery_eval_);
                    if (!fv) return std::unexpected(fv.error());
                    for (std::size_t pos = 0; pos < pn; ++pos) {
                        output_rows_[pidx[pos]][out_col] = *fv;
                    }
                } else if (fn.name == "last_value") {
                    if (fn.args.size() != 1) {
                        return make_error(ErrorCode::SemanticError,
                                          "last_value() requires 1 argument");
                    }
                    for (const auto& [gs, ge] : peer_groups) {
                        auto lv = evaluate_expr(*fn.args[0], input_schema_.get(),
                                                &input_rows[pidx[ge - 1]], params_, subquery_eval_);
                        if (!lv) return std::unexpected(lv.error());
                        for (std::size_t pos = gs; pos < ge; ++pos) {
                            output_rows_[pidx[pos]][out_col] = *lv;
                        }
                    }
                } else if (is_aggregate_function(fn.name)) {
                    AggState st{};
                    for (const auto& [gs, ge] : peer_groups) {
                        for (std::size_t pos = gs; pos < ge; ++pos) {
                            Value arg_val{std::monostate{}};
                            if (!fn.is_star && !fn.args.empty()) {
                                auto av = evaluate_expr(*fn.args[0], input_schema_.get(),
                                                        &input_rows[pidx[pos]], params_,
                                                        subquery_eval_);
                                if (!av) return std::unexpected(av.error());
                                arg_val = std::move(*av);
                            }
                            if (auto ar = win_agg_accumulate(st, fn.name, arg_val, fn.is_star);
                                !ar) {
                                return ar;
                            }
                        }
                        Value frame_val = win_agg_finalize(st, fn.name);
                        for (std::size_t pos = gs; pos < ge; ++pos) {
                            output_rows_[pidx[pos]][out_col] = frame_val;
                        }
                    }
                } else {
                    return make_error(ErrorCode::SemanticError,
                                      "Unsupported window function: " + fn.name);
                }
            }
        }
    }

    return {};
}

Result<std::optional<Tuple>> WindowExecutor::next()
{
    if (cursor_ >= output_rows_.size()) {
        return std::nullopt;
    }
    return std::move(output_rows_[cursor_++]);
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

    bool auto_inc_dirty = false;
    for (const auto& row_exprs : stmt_.rows) {
        if (row_exprs.size() != col_indices.size()) {
            return make_error(ErrorCode::SemanticError,
                              "INSERT column count (" + std::to_string(col_indices.size()) +
                                  ") does not match VALUES count (" +
                                  std::to_string(row_exprs.size()) + ")");
        }

        Tuple tuple(table_->columns.size(), Value{std::monostate{}});
        // Apply column DEFAULT values first; explicit VALUES overwrite them below.
        for (std::size_t c = 0; c < table_->columns.size(); ++c) {
            if (table_->columns[c].default_value.has_value()) {
                tuple[c] = *table_->columns[c].default_value;
            }
        }
        for (std::size_t i = 0; i < row_exprs.size(); ++i) {
            auto val = evaluate_expr(*row_exprs[i], nullptr, nullptr, ctx_.params,
                                     ctx_.subquery_eval, ctx_.outer_ctx);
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

        // Handle AUTO_INCREMENT / SERIAL columns atomically under heap_mutex.
        {
            bool has_ai_col = false;
            for (const auto& col : table_->columns) {
                if (col.auto_increment) {
                    has_ai_col = true;
                    break;
                }
            }
            if (has_ai_col) {
                std::lock_guard ai_lock(*table_->heap_mutex);
                for (std::size_t c = 0; c < table_->columns.size(); ++c) {
                    const ColumnDef& col = table_->columns[c];
                    if (!col.auto_increment) continue;
                    if (is_null(tuple[c])) {
                        tuple[c] = Value{table_->next_auto_inc_id++};
                        auto_inc_dirty = true;
                    } else if (const auto* iv = std::get_if<int64_t>(&tuple[c])) {
                        if (*iv >= table_->next_auto_inc_id) {
                            table_->next_auto_inc_id = *iv + 1;
                            auto_inc_dirty = true;
                        }
                    }
                }
            }
        }

        // Enforce NOT NULL / PRIMARY KEY constraints.
        for (std::size_t c = 0; c < table_->columns.size(); ++c) {
            const ColumnDef& col = table_->columns[c];
            if (!col.nullable && is_null(tuple[c])) {
                return make_error(ErrorCode::ConstraintViolation,
                                  "NOT NULL constraint violated for column '" + col.name + "'");
            }
        }

        // Fire BEFORE INSERT triggers (errors abort the statement / roll back txn).
        if (ctx_.trigger_runner != nullptr && *ctx_.trigger_runner) {
            if (auto tr = (*ctx_.trigger_runner)(TriggerTiming::BEFORE, TriggerEvent::INSERT,
                                                 *table_, nullptr, &tuple);
                !tr) {
                return std::unexpected(tr.error());
            }
        }

        // Enforce CHECK and FOREIGN KEY constraints.
        if (auto chk = validate_check_constraints(*table_, tuple); !chk) {
            return std::unexpected(chk.error());
        }
        if (auto fkr = validate_foreign_keys_on_write(ctx_, *table_, tuple); !fkr) {
            return std::unexpected(fkr.error());
        }

        // Pre-check unique indexes before modifying heap storage (handles ON CONFLICT).
        std::optional<RID> conflict_rid;
        for (std::size_t idx_pos = 0; idx_pos < table_->indexes.size(); ++idx_pos) {
            const auto& idx_info = table_->indexes[idx_pos];
            if (!idx_info.is_unique || idx_info.is_fulltext) {
                continue;
            }
            auto key_opt = extract_index_key(idx_info, tuple);
            if (!key_opt.has_value()) {
                continue;
            }
            auto tree = open_index_tree(ctx_, table_.get(), idx_pos);
            auto found = tree.find(*key_opt);
            if (!found) {
                return std::unexpected(found.error());
            }
            if (found->has_value()) {
                if (stmt_.on_conflict.action == OnConflictClause::Action::NONE) {
                    return make_error(ErrorCode::ConstraintViolation,
                                      "Duplicate key violation in unique index '" + idx_info.name +
                                          "': " + value_to_string(*key_opt));
                }
                conflict_rid = **found;
                break;
            }
        }

        if (conflict_rid.has_value()) {
            if (stmt_.on_conflict.action == OnConflictClause::Action::DO_NOTHING) {
                continue;
            }
            // ON CONFLICT DO UPDATE: fetch existing row at *conflict_rid and update it.
            Tuple existing_tuple;
            {
                RID resolved_rid = *conflict_rid;
                auto rg = ctx_.buffer_pool->fetch_page_read(resolved_rid.page_id);
                if (!rg) return std::unexpected(rg.error());
                storage::ConstSlottedPage sp(rg->data());
                if (sp.is_slot_forwarded(resolved_rid.slot_id)) {
                    auto target = sp.forwarded_rid(resolved_rid.slot_id);
                    if (!target) {
                        return make_error(ErrorCode::CorruptPage,
                                          "Missing forwarded RID in ON CONFLICT");
                    }
                    resolved_rid = *target;
                    rg = ctx_.buffer_pool->fetch_page_read(resolved_rid.page_id);
                    if (!rg) return std::unexpected(rg.error());
                    storage::ConstSlottedPage sp2(rg->data());
                    auto raw = sp2.get_tuple(resolved_rid.slot_id);
                    if (!raw) return std::unexpected(raw.error());
                    auto dec = decode_mvcc_tuple(ctx_, *raw);
                    if (!dec) return std::unexpected(dec.error());
                    existing_tuple = std::move(*dec);
                } else {
                    auto raw = sp.get_tuple(resolved_rid.slot_id);
                    if (!raw) return std::unexpected(raw.error());
                    auto dec = decode_mvcc_tuple(ctx_, *raw);
                    if (!dec) return std::unexpected(dec.error());
                    existing_tuple = std::move(*dec);
                }
                pad_tuple_to_schema(existing_tuple, *table_);
            }

            // Build combined schema (table + excluded) so EXCLUDED.col works in DO UPDATE SET.
            auto combined_schema = std::make_shared<TableInfo>();
            combined_schema->name = table_->name;
            for (const auto& c : table_->columns) {
                ColumnDef cd = c;
                cd.table_qualifier = table_->name;
                combined_schema->columns.push_back(std::move(cd));
            }
            for (const auto& c : table_->columns) {
                ColumnDef cd = c;
                cd.table_qualifier = "excluded";
                combined_schema->columns.push_back(std::move(cd));
            }
            Tuple combined_tuple = existing_tuple;
            combined_tuple.insert(combined_tuple.end(), tuple.begin(), tuple.end());

            // Evaluate DO UPDATE SET assignments into literal expressions for UpdateExecutor.
            UpdateStmt upsert_upd{};
            upsert_upd.table_name = table_->name;
            for (const auto& a : stmt_.on_conflict.update_assignments) {
                auto v = evaluate_expr(*a.value, combined_schema.get(), &combined_tuple,
                                       ctx_.params);
                if (!v) return std::unexpected(v.error());
                upsert_upd.assignments.push_back(
                    Assignment{a.column_name, std::make_unique<Expr>(Expr{LiteralExpr{*v}})});
            }

            struct SingleRidExecutor : public Executor {
                std::vector<std::string> cols;
                RID target_rid;
                Tuple row;
                bool emitted{false};
                Result<void> init() override
                {
                    emitted = false;
                    return {};
                }
                Result<std::optional<Tuple>> next() override
                {
                    if (emitted) return std::nullopt;
                    emitted = true;
                    return row;
                }
                const std::vector<std::string>& output_columns() const override { return cols; }
                RID last_rid() const noexcept override { return target_rid; }
            };
            auto single_scan = std::make_unique<SingleRidExecutor>();
            single_scan->target_rid = *conflict_rid;
            single_scan->row = existing_tuple;
            UpdateExecutor upd_exec(ctx_, table_, std::move(single_scan), upsert_upd);
            if (auto r = upd_exec.init(); !r) return std::unexpected(r.error());
            if (auto r = upd_exec.next(); !r) return std::unexpected(r.error());
            inserted_count_ += upd_exec.affected_rows();
            for (const auto& rr : upd_exec.returning_rows()) {
                returning_rows_.push_back(rr);
            }
            continue;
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
            const auto& idx_info = table_->indexes[idx_pos];
            if (idx_info.is_fulltext) {
                if (idx_info.column_index < tuple.size() && !is_null(tuple[idx_info.column_index])) {
                    auto tree = open_index_tree(ctx_, table_.get(), idx_pos);
                    if (auto res = index::FtsIndex::index_document(
                            tree, value_to_string(tuple[idx_info.column_index]), *rid, ctx_.txn);
                        !res) {
                        return std::unexpected(res.error());
                    }
                }
                continue;
            }
            auto key_opt = extract_index_key(idx_info, tuple);
            if (!key_opt.has_value()) {
                continue;
            }
            auto tree = open_index_tree(ctx_, table_.get(), idx_pos);
            if (auto res = tree.insert(*key_opt, *rid, ctx_.txn); !res) {
                if (res.error().code == ErrorCode::DuplicateKey) {
                    return make_error(ErrorCode::ConstraintViolation, res.error().message);
                }
                return std::unexpected(res.error());
            }
        }

        // Fire AFTER INSERT triggers.
        if (ctx_.trigger_runner != nullptr && *ctx_.trigger_runner) {
            if (auto tr = (*ctx_.trigger_runner)(TriggerTiming::AFTER, TriggerEvent::INSERT,
                                                 *table_, nullptr, &tuple);
                !tr) {
                return std::unexpected(tr.error());
            }
        }

        returning_rows_.push_back(std::move(tuple));
        ++inserted_count_;
    }

    if (auto_inc_dirty && ctx_.catalog != nullptr) {
        if (auto sr = ctx_.catalog->save(ctx_.txn); !sr) {
            return std::unexpected(sr.error());
        }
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
            auto val = evaluate_expr(*expr, table_.get(), &old_tuple, ctx_.params,
                                     ctx_.subquery_eval, ctx_.outer_ctx);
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

        // Fire BEFORE UPDATE triggers.
        if (ctx_.trigger_runner != nullptr && *ctx_.trigger_runner) {
            if (auto tr = (*ctx_.trigger_runner)(TriggerTiming::BEFORE, TriggerEvent::UPDATE,
                                                 *table_, &old_tuple, &new_tuple);
                !tr) {
                return std::unexpected(tr.error());
            }
        }

        if (auto chk = validate_check_constraints(*table_, new_tuple); !chk) {
            return std::unexpected(chk.error());
        }
        if (auto fkr = validate_foreign_keys_on_write(ctx_, *table_, new_tuple); !fkr) {
            return std::unexpected(fkr.error());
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
            const auto old_key = extract_index_key(table_->indexes[idx_pos], old_tuple);
            const auto new_key = extract_index_key(table_->indexes[idx_pos], new_tuple);
            const bool key_changed =
                (old_key.has_value() != new_key.has_value()) ||
                (old_key.has_value() && new_key.has_value() &&
                 compare_keys(*old_key, *new_key) != 0);
            if (table_->indexes[idx_pos].is_fulltext) {
                const uint32_t ci = table_->indexes[idx_pos].column_index;
                auto tree = open_index_tree(ctx_, table_.get(), idx_pos);
                if (ci < old_tuple.size() && !is_null(old_tuple[ci])) {
                    if (auto r = index::FtsIndex::remove_document(
                            tree, value_to_string(old_tuple[ci]), old_rid, ctx_.txn);
                        !r) {
                        return std::unexpected(r.error());
                    }
                }
                if (ci < new_tuple.size() && !is_null(new_tuple[ci])) {
                    if (auto r = index::FtsIndex::index_document(
                            tree, value_to_string(new_tuple[ci]), new_rid, ctx_.txn);
                        !r) {
                        return std::unexpected(r.error());
                    }
                }
                continue;
            }
            const bool rid_changed = new_rid != old_rid && !forwarded_old_slot;
            if (!key_changed && !rid_changed) {
                continue;
            }
            auto tree = open_index_tree(ctx_, table_.get(), idx_pos);
            if (old_key.has_value()) {
                if (auto r = remove_index_entry(ctx_, tree, *old_key, old_rid); !r) {
                    return std::unexpected(r.error());
                }
            }
            if (new_key.has_value()) {
                if (auto r = tree.insert(*new_key, new_rid, ctx_.txn); !r) {
                    if (r.error().code == ErrorCode::DuplicateKey) {
                        return make_error(ErrorCode::ConstraintViolation, r.error().message);
                    }
                    return std::unexpected(r.error());
                }
            }
        }

        // Fire AFTER UPDATE triggers.
        if (ctx_.trigger_runner != nullptr && *ctx_.trigger_runner) {
            if (auto tr = (*ctx_.trigger_runner)(TriggerTiming::AFTER, TriggerEvent::UPDATE,
                                                 *table_, &old_tuple, &new_tuple);
                !tr) {
                return std::unexpected(tr.error());
            }
        }

        returning_rows_.push_back(std::move(new_tuple));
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

        // Fire BEFORE DELETE triggers.
        if (ctx_.trigger_runner != nullptr && *ctx_.trigger_runner) {
            if (auto tr = (*ctx_.trigger_runner)(TriggerTiming::BEFORE, TriggerEvent::DELETE,
                                                 *table_, &tuple, nullptr);
                !tr) {
                return std::unexpected(tr.error());
            }
        }

        // Enforce referencing FOREIGN KEY constraints (RESTRICT or ON DELETE CASCADE).
        if (auto fkd = enforce_foreign_keys_on_delete(ctx_, *table_, tuple); !fkd) {
            return std::unexpected(fkd.error());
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
            if (table_->indexes[idx_pos].is_fulltext) {
                const uint32_t ci = table_->indexes[idx_pos].column_index;
                if (ci < tuple.size() && !is_null(tuple[ci])) {
                    auto tree = open_index_tree(ctx_, table_.get(), idx_pos);
                    if (auto r = index::FtsIndex::remove_document(
                            tree, value_to_string(tuple[ci]), rid, ctx_.txn);
                        !r) {
                        return std::unexpected(r.error());
                    }
                }
                continue;
            }
            auto key_opt = extract_index_key(table_->indexes[idx_pos], tuple);
            if (!key_opt.has_value()) {
                continue;
            }
            auto tree = open_index_tree(ctx_, table_.get(), idx_pos);
            if (auto r = remove_index_entry(ctx_, tree, *key_opt, rid); !r) {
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
        // Fire AFTER DELETE triggers.
        if (ctx_.trigger_runner != nullptr && *ctx_.trigger_runner) {
            if (auto tr = (*ctx_.trigger_runner)(TriggerTiming::AFTER, TriggerEvent::DELETE,
                                                 *table_, &tuple, nullptr);
                !tr) {
                return std::unexpected(tr.error());
            }
        }

        returning_rows_.push_back(tuple);
        ++deleted_count_;
    }

    return Tuple{Value{static_cast<int64_t>(deleted_count_)}};
}

// ---- QueryEngine ----

QueryEngine::QueryEngine(storage::BufferPool* buffer_pool, Catalog* catalog,
                         transaction::TransactionManager* txn_manager,
                         StatsCatalog* stats_catalog, std::size_t work_mem_bytes,
                         std::filesystem::path temp_dir)
    : buffer_pool_(buffer_pool),
      catalog_(catalog),
      txn_manager_(txn_manager),
      stats_catalog_(stats_catalog),
      work_mem_bytes_(work_mem_bytes > 0 ? work_mem_bytes : (4 * 1024 * 1024)),
      temp_dir_(std::move(temp_dir))
{}

std::unique_ptr<Executor> QueryEngine::build_scan_executor(
    ExecutionContext ctx, std::shared_ptr<const TableInfo> table, const Expr* where_clause,
    bool& used_index, const std::vector<SelectItem>* select_list,
    const std::vector<OrderByItem>* order_by, std::optional<uint64_t> limit, bool has_group_by,
    bool has_distinct, bool* out_order_by_satisfied)
{
    used_index = false;
    if (out_order_by_satisfied != nullptr) {
        *out_order_by_satisfied = false;
    }

    Optimizer opt(stats_catalog_);
    auto choice = opt.choose_scan(*table, where_clause, select_list, order_by, limit,
                                  has_group_by, ctx.params, has_distinct);

    std::unique_ptr<Executor> scan;
    if (choice.strategy == ScanStrategy::INDEX_ONLY_SCAN && choice.index.has_value()) {
        used_index = true;
        if (out_order_by_satisfied != nullptr) {
            *out_order_by_satisfied = choice.order_by_satisfied;
        }
        scan = std::make_unique<IndexOnlyScanExecutor>(
            ctx, table, std::move(*choice.index), std::move(choice.low), std::move(choice.high),
            choice.low_inclusive, choice.high_inclusive, choice.descending);
    } else if (choice.strategy == ScanStrategy::INDEX_SCAN && choice.index.has_value()) {
        used_index = true;
        if (out_order_by_satisfied != nullptr) {
            *out_order_by_satisfied = choice.order_by_satisfied;
        }
        scan = std::make_unique<IndexScanExecutor>(
            ctx, table, std::move(*choice.index), std::move(choice.low), std::move(choice.high),
            choice.low_inclusive, choice.high_inclusive, choice.descending);
    } else {
        scan = std::make_unique<SeqScanExecutor>(ctx, table);
    }

    if (where_clause != nullptr) {
        return std::make_unique<FilterExecutor>(std::move(scan), std::move(table), where_clause,
                                                ctx.params, ctx.subquery_eval, ctx.outer_ctx);
    }
    return scan;
}

Result<QueryResult> QueryEngine::execute_statement(const Statement& stmt,
                                                   transaction::Transaction* txn,
                                                   const std::vector<Value>* params,
                                                   const OuterRowContext* outer_ctx)
{
    if (const auto* s = std::get_if<CreateTableStmt>(&stmt)) {
        return exec_create_table(*s, txn);
    }
    if (const auto* s = std::get_if<DropTableStmt>(&stmt)) {
        return exec_drop_table(*s, txn);
    }
    if (const auto* s = std::get_if<DropIndexStmt>(&stmt)) {
        return exec_drop_index(*s, txn);
    }
    if (const auto* s = std::get_if<AlterTableStmt>(&stmt)) {
        return exec_alter_table(*s, txn);
    }
    if (const auto* s = std::get_if<CreateIndexStmt>(&stmt)) {
        return exec_create_index(*s, txn);
    }
    if (const auto* s = std::get_if<CreateViewStmt>(&stmt)) {
        return exec_create_view(*s, txn);
    }
    if (const auto* s = std::get_if<DropViewStmt>(&stmt)) {
        return exec_drop_view(*s, txn);
    }
    if (const auto* s = std::get_if<CreateTriggerStmt>(&stmt)) {
        return exec_create_trigger(*s, txn);
    }
    if (const auto* s = std::get_if<DropTriggerStmt>(&stmt)) {
        return exec_drop_trigger(*s, txn);
    }
    if (const auto* s = std::get_if<InsertStmt>(&stmt)) {
        return exec_insert(*s, txn, params, outer_ctx);
    }
    if (const auto* s = std::get_if<SelectStmt>(&stmt)) {
        return exec_select(*s, txn, params, outer_ctx);
    }
    if (const auto* s = std::get_if<UpdateStmt>(&stmt)) {
        return exec_update(*s, txn, params, outer_ctx);
    }
    if (const auto* s = std::get_if<DeleteStmt>(&stmt)) {
        return exec_delete(*s, txn, params, outer_ctx);
    }
    if (const auto* s = std::get_if<VacuumStmt>(&stmt)) {
        return exec_vacuum(*s);
    }
    if (const auto* s = std::get_if<AnalyzeStmt>(&stmt)) {
        return exec_analyze(*s, txn);
    }
    return make_error(ErrorCode::InvalidArgument,
                      "Transaction control statements must be handled by Database");
}

Result<std::string> QueryEngine::explain_statement(const Statement& stmt) const
{
    Optimizer opt(stats_catalog_);

    auto fmt_cost = [](const CostEstimate& c) -> std::string {
        char buf[128];
        std::snprintf(buf, sizeof(buf), " [rows=%.0f, cost=%.2f..%.2f]",
                      c.estimated_rows, c.startup_cost, c.total_cost);
        return std::string(buf);
    };

    auto format_scan_choice = [&](const TableInfo* table, const Expr* where_clause,
                                  const ScanPlanChoice& choice) -> std::string {
        std::string out;
        if (choice.strategy == ScanStrategy::INDEX_ONLY_SCAN && choice.index.has_value()) {
            out += "IndexOnlyScan(" + table->name + " via " + choice.index->name + " on " +
                   choice.index->column_name;
            if (choice.descending) {
                out += ", DESC";
            }
            if (choice.low.has_value() || choice.high.has_value()) {
                out += ", range=";
                out += choice.low_inclusive ? "[" : "(";
                out += choice.low.has_value() ? value_to_string(*choice.low) : "-inf";
                out += ", ";
                out += choice.high.has_value() ? value_to_string(*choice.high) : "+inf";
                out += choice.high_inclusive ? "]" : ")";
            }
            out += ")";
        } else if (choice.strategy == ScanStrategy::INDEX_SCAN && choice.index.has_value()) {
            out += "IndexScan(" + table->name + " via " + choice.index->name + " on " +
                   choice.index->column_name;
            if (choice.descending) {
                out += ", DESC";
            }
            if (choice.low.has_value() || choice.high.has_value()) {
                out += ", range=";
                out += choice.low_inclusive ? "[" : "(";
                out += choice.low.has_value() ? value_to_string(*choice.low) : "-inf";
                out += ", ";
                out += choice.high.has_value() ? value_to_string(*choice.high) : "+inf";
                out += choice.high_inclusive ? "]" : ")";
            }
            out += ")";
        } else {
            out += "SeqScan(" + table->name + ")";
        }
        out += fmt_cost(choice.cost);
        if (where_clause != nullptr) {
            out = "Filter -> " + out;
        }
        return out;
    };

    if (const auto* s = std::get_if<SelectStmt>(&stmt)) {
        const std::string primary_name =
            s->from_table.has_value() ? s->from_table->table_name : s->table_name;
        if (primary_name.empty()) {
            return "Project -> MaterializedScan()";
        }
        auto table = catalog_->get_table(primary_name);
        if (table == nullptr) {
            return make_error(ErrorCode::SemanticError, "Table not found: " + primary_name);
        }

        if (!s->joins.empty()) {
            std::string plan = "SeqScan(" + table->name + ")";
            double cur_rows = opt.estimate_table_rows(*table);
            auto cur_schema = table;
            for (const auto& j : s->joins) {
                auto rtbl = catalog_->get_table(j.right.table_name);
                if (rtbl == nullptr) {
                    return make_error(ErrorCode::SemanticError,
                                      "Table not found: " + j.right.table_name);
                }
                const double rrows = opt.estimate_table_rows(*rtbl);
                auto jchoice =
                    opt.choose_join(j.type, *cur_schema, cur_rows, *rtbl, rrows,
                                    j.on_condition.get());
                const std::string jname =
                    (jchoice.strategy == JoinStrategy::HASH_JOIN) ? "HashJoin" : "NestedLoopJoin";
                plan = jname + "(" + plan + ", SeqScan(" + rtbl->name + "))" +
                       fmt_cost(jchoice.cost);
                cur_rows = jchoice.cost.estimated_rows;
                auto merged = std::make_shared<TableInfo>();
                merged->name = cur_schema->name + "_" + rtbl->name;
                merged->columns = cur_schema->columns;
                merged->columns.insert(merged->columns.end(), rtbl->columns.begin(),
                                       rtbl->columns.end());
                cur_schema = std::move(merged);
            }
            if (s->where_clause != nullptr) {
                plan = "Filter -> " + plan;
            }
            if (!s->group_by.empty() || s->having_clause != nullptr) {
                plan = "HashAggregate -> " + plan;
            }
            if (!s->order_by.empty()) {
                plan = "Sort -> " + plan;
            }
            if (s->distinct) {
                plan = "Distinct -> " + plan;
            }
            if (s->limit.has_value()) {
                plan = "Limit(" + std::to_string(*s->limit) + ") -> " + plan;
            }
            return "Project -> " + plan;
        }

        const bool has_agg = !s->group_by.empty() || s->having_clause != nullptr;
        auto choice = opt.choose_scan(*table, s->where_clause.get(), &s->select_list, &s->order_by,
                                      s->limit, has_agg, nullptr, s->distinct);
        std::string plan = format_scan_choice(table.get(), s->where_clause.get(), choice);
        if (has_agg) {
            plan = "HashAggregate -> " + plan;
        }
        if (!s->order_by.empty() && !choice.order_by_satisfied) {
            plan = "Sort -> " + plan;
        }
        if (s->distinct) {
            plan = "Distinct -> " + plan;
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
        auto choice = opt.choose_scan(*table, s->where_clause.get(), nullptr, nullptr,
                                      std::nullopt, false, nullptr, false);
        return "Update(" + s->table_name + ") -> " +
               format_scan_choice(table.get(), s->where_clause.get(), choice);
    }
    if (const auto* s = std::get_if<DeleteStmt>(&stmt)) {
        auto table = catalog_->get_table(s->table_name);
        if (table == nullptr) {
            return make_error(ErrorCode::SemanticError, "Table not found: " + s->table_name);
        }
        auto choice = opt.choose_scan(*table, s->where_clause.get(), nullptr, nullptr,
                                      std::nullopt, false, nullptr, false);
        return "Delete(" + s->table_name + ") -> " +
               format_scan_choice(table.get(), s->where_clause.get(), choice);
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
    if (const auto* s = std::get_if<CreateViewStmt>(&stmt)) {
        return "DDL CreateView(" + s->view_name + ")";
    }
    if (const auto* s = std::get_if<DropViewStmt>(&stmt)) {
        return "DDL DropView(" + s->view_name + ")";
    }
    if (const auto* s = std::get_if<AnalyzeStmt>(&stmt)) {
        return "ANALYZE(" + (s->table_name.has_value() ? *s->table_name : std::string("*")) + ")";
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

    TableInfo info{};
    info.name = stmt.table_name;
    info.columns = stmt.columns;
    info.check_constraints = stmt.check_constraints;
    info.foreign_keys = stmt.foreign_keys;

    std::unordered_set<std::string> seen_cols;
    std::vector<uint32_t> pk_col_indices;
    for (std::size_t i = 0; i < info.columns.size(); ++i) {
        const std::string lower = to_lower_ascii(info.columns[i].name);
        if (!seen_cols.insert(lower).second) {
            return make_error(ErrorCode::SemanticError,
                              "Duplicate column name: " + info.columns[i].name);
        }
        if (info.columns[i].default_value.has_value()) {
            auto coerced = coerce_value(*info.columns[i].default_value, info.columns[i].type);
            if (!coerced) {
                return make_error(ErrorCode::SemanticError,
                                  "DEFAULT value type mismatch for column '" +
                                      info.columns[i].name + "'");
            }
            info.columns[i].default_value = std::move(*coerced);
        }
        if (info.columns[i].primary_key) {
            pk_col_indices.push_back(static_cast<uint32_t>(i));
        }
    }

    // Apply table-level composite PRIMARY KEY (c1, c2, ...).
    if (!stmt.primary_key_columns.empty()) {
        if (!pk_col_indices.empty()) {
            return make_error(ErrorCode::SemanticError,
                              "Multiple PRIMARY KEY definitions are not allowed");
        }
        for (const auto& pk_name : stmt.primary_key_columns) {
            auto idx = info.find_column(pk_name);
            if (!idx) {
                return make_error(ErrorCode::SemanticError,
                                  "PRIMARY KEY column does not exist: " + pk_name);
            }
            info.columns[*idx].primary_key = true;
            info.columns[*idx].nullable = false;
            pk_col_indices.push_back(static_cast<uint32_t>(*idx));
        }
    }

    // Automatically create a unique B+ Tree index for single or composite PRIMARY KEY.
    if (pk_col_indices.size() == 1) {
        const ColumnDef& pk_col = info.columns[pk_col_indices[0]];
        auto tree = index::BPlusTree::create(buffer_pool_, pk_col.type, /*unique=*/true,
                                             txn_manager_, txn);
        if (!tree) {
            return std::unexpected(tree.error());
        }
        IndexInfo idx_info{};
        idx_info.name = "__pk_" + info.name;
        idx_info.table_name = info.name;
        idx_info.column_name = pk_col.name;
        idx_info.column_index = pk_col_indices[0];
        idx_info.key_type = pk_col.type;
        idx_info.root_page_id = tree->root_page_id();
        idx_info.is_unique = true;
        info.indexes.push_back(std::move(idx_info));
    } else if (pk_col_indices.size() > 1) {
        auto tree = index::BPlusTree::create(buffer_pool_, DataType::BLOB, /*unique=*/true,
                                             txn_manager_, txn);
        if (!tree) {
            return std::unexpected(tree.error());
        }
        IndexInfo idx_info{};
        idx_info.name = "__pk_" + info.name;
        idx_info.table_name = info.name;
        idx_info.column_name = info.columns[pk_col_indices[0]].name;
        idx_info.column_index = pk_col_indices[0];
        idx_info.key_type = DataType::BLOB;
        idx_info.root_page_id = tree->root_page_id();
        idx_info.is_unique = true;
        idx_info.column_indices = pk_col_indices;
        for (uint32_t ci : pk_col_indices) {
            idx_info.column_names.push_back(info.columns[ci].name);
        }
        info.indexes.push_back(std::move(idx_info));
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
    if (stats_catalog_ != nullptr) {
        stats_catalog_->erase_table_stats(stmt.table_name);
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

Result<QueryResult> QueryEngine::exec_drop_index(const DropIndexStmt& stmt,
                                                 transaction::Transaction* txn)
{
    if (!catalog_->index_exists(stmt.index_name)) {
        if (stmt.if_exists) {
            QueryResult res{};
            res.message = "Index '" + stmt.index_name + "' does not exist";
            return res;
        }
        return make_error(ErrorCode::SemanticError,
                          "Index does not exist: " + stmt.index_name);
    }

    auto dropped = catalog_->drop_index(stmt.index_name, txn);
    if (!dropped) {
        return std::unexpected(dropped.error());
    }
    const IndexInfo& idx = dropped->second;
    index::BPlusTree tree(buffer_pool_, idx.root_page_id, idx.key_type, idx.is_unique, txn_manager_,
                          {}, 0, idx.tree_latch);
    std::vector<PageID> pages_to_reclaim;
    if (auto idx_pages = tree.collect_all_pages(); idx_pages.has_value()) {
        pages_to_reclaim = std::move(*idx_pages);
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
    res.message = "Dropped index '" + stmt.index_name + "'";
    return res;
}

Result<QueryResult> QueryEngine::exec_alter_table(const AlterTableStmt& stmt,
                                                  transaction::Transaction* txn)
{
    auto table = catalog_->get_table(stmt.table_name);
    if (table == nullptr) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + stmt.table_name);
    }

    if (stmt.action == AlterTableStmt::Action::RENAME_TABLE) {
        if (auto r = catalog_->rename_table(stmt.table_name, stmt.new_name, txn); !r) {
            return std::unexpected(r.error());
        }
        QueryResult res{};
        res.message = "Renamed table '" + stmt.table_name + "' to '" + stmt.new_name + "'";
        return res;
    }

    if (stmt.action == AlterTableStmt::Action::ADD_COLUMN) {
        if (table->find_column(stmt.new_column.name).has_value()) {
            return make_error(ErrorCode::SemanticError,
                              "Column already exists: " + stmt.new_column.name);
        }
        ColumnDef col = stmt.new_column;
        if (col.default_value.has_value()) {
            auto coerced = coerce_value(*col.default_value, col.type);
            if (!coerced) {
                return make_error(ErrorCode::SemanticError,
                                  "DEFAULT value type mismatch for column '" + col.name + "'");
            }
            col.default_value = std::move(*coerced);
        } else if (!col.nullable) {
            // Check if table already has live rows; NOT NULL without DEFAULT requires empty table.
            ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn);
            SeqScanExecutor scan(ctx, table);
            if (auto r = scan.init(); !r) return std::unexpected(r.error());
            auto first = scan.next();
            if (!first) return std::unexpected(first.error());
            if (first->has_value()) {
                return make_error(ErrorCode::ConstraintViolation,
                                  "Cannot ADD NOT NULL column '" + col.name +
                                      "' without DEFAULT to non-empty table");
            }
        }
        table->columns.push_back(std::move(col));
        if (auto r = catalog_->save(txn); !r) {
            table->columns.pop_back();
            return std::unexpected(r.error());
        }
        QueryResult res{};
        res.message = "Added column '" + stmt.new_column.name + "' to '" + stmt.table_name + "'";
        return res;
    }

    if (stmt.action == AlterTableStmt::Action::RENAME_COLUMN) {
        auto idx = table->find_column(stmt.column_name);
        if (!idx) {
            return make_error(ErrorCode::SemanticError,
                              "Column does not exist: " + stmt.column_name);
        }
        if (table->find_column(stmt.new_name).has_value()) {
            return make_error(ErrorCode::SemanticError,
                              "Column already exists: " + stmt.new_name);
        }
        const std::string old_name = table->columns[*idx].name;
        table->columns[*idx].name = stmt.new_name;
        for (auto& ix : table->indexes) {
            if (ix.column_index == *idx) {
                ix.column_name = stmt.new_name;
            }
            for (std::size_t k = 0; k < ix.column_indices.size() && k < ix.column_names.size();
                 ++k) {
                if (ix.column_indices[k] == *idx) {
                    ix.column_names[k] = stmt.new_name;
                }
            }
        }
        if (auto r = catalog_->save(txn); !r) {
            table->columns[*idx].name = old_name;
            return std::unexpected(r.error());
        }
        QueryResult res{};
        res.message = "Renamed column '" + stmt.column_name + "' to '" + stmt.new_name + "'";
        return res;
    }

    // DROP_COLUMN
    auto drop_idx = table->find_column(stmt.column_name);
    if (!drop_idx) {
        return make_error(ErrorCode::SemanticError,
                          "Column does not exist: " + stmt.column_name);
    }
    if (table->columns.size() <= 1) {
        return make_error(ErrorCode::SemanticError, "Cannot drop the only column of a table");
    }
    if (table->columns[*drop_idx].primary_key) {
        return make_error(ErrorCode::SemanticError, "Cannot drop a PRIMARY KEY column");
    }
    for (const auto& ix : table->indexes) {
        if (ix.column_index == *drop_idx) {
            return make_error(ErrorCode::SemanticError,
                              "Cannot drop indexed column '" + stmt.column_name + "'");
        }
        for (uint32_t ci : ix.column_indices) {
            if (ci == *drop_idx) {
                return make_error(ErrorCode::SemanticError,
                                  "Cannot drop indexed column '" + stmt.column_name + "'");
            }
        }
    }

    // Rewrite live tuples on heap pages removing column *drop_idx.
    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn);
    std::vector<std::pair<RID, Tuple>> live_rows;
    {
        SeqScanExecutor scan(ctx, table);
        if (auto r = scan.init(); !r) return std::unexpected(r.error());
        while (true) {
            auto row = scan.next();
            if (!row) return std::unexpected(row.error());
            if (!row->has_value()) break;
            live_rows.emplace_back(scan.last_rid(), std::move(**row));
        }
    }
    const TxnID writer_tid = (txn != nullptr) ? txn->txn_id : 0;
    for (auto& [rid, tup] : live_rows) {
        if (*drop_idx < tup.size()) {
            tup.erase(tup.begin() + static_cast<std::ptrdiff_t>(*drop_idx));
        }
        auto new_bytes = serialize_tuple(tup);
        if (!new_bytes) return std::unexpected(new_bytes.error());

        auto wg = buffer_pool_->fetch_page_write(rid.page_id);
        if (!wg) return std::unexpected(wg.error());
        storage::SlottedPage sp(wg->data());
        auto raw_old = sp.get_tuple(rid.slot_id);
        if (!raw_old) return std::unexpected(raw_old.error());
        std::vector<std::byte> old_raw(raw_old->begin(), raw_old->end());
        auto hdr = transaction::MvccManager::decode_header(old_raw);
        if (writer_tid != 0) {
            hdr.xmin = writer_tid;
            hdr.xmax = INVALID_TXN_ID;
        }
        auto encoded_new = encode_mvcc_tuple(ctx, hdr, *new_bytes);
        if (!encoded_new) return std::unexpected(encoded_new.error());
        if (auto u = sp.update_tuple(rid.slot_id, *encoded_new); !u) {
            return std::unexpected(u.error());
        }
        if (txn != nullptr && txn_manager_ != nullptr) {
            auto lsn = txn_manager_->log_update(*txn, rid.page_id, rid.slot_id, old_raw,
                                                *encoded_new);
            if (!lsn) return std::unexpected(lsn.error());
            sp.set_lsn(*lsn);
        }
    }

    table->columns.erase(table->columns.begin() + static_cast<std::ptrdiff_t>(*drop_idx));
    for (auto& ix : table->indexes) {
        if (ix.column_index > *drop_idx) {
            --ix.column_index;
        }
        for (uint32_t& ci : ix.column_indices) {
            if (ci > *drop_idx) --ci;
        }
    }
    if (auto r = catalog_->save(txn); !r) {
        return std::unexpected(r.error());
    }

    QueryResult res{};
    res.message = "Dropped column '" + stmt.column_name + "' from '" + stmt.table_name + "'";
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

    std::vector<std::string> target_col_names = stmt.column_names;
    if (target_col_names.empty()) {
        target_col_names.push_back(stmt.column_name);
    }
    std::vector<uint32_t> target_col_indices;
    target_col_indices.reserve(target_col_names.size());
    for (const auto& cn : target_col_names) {
        auto ci = table->find_column(cn);
        if (!ci) {
            return make_error(ErrorCode::SemanticError,
                              "Column '" + cn + "' does not exist in table '" + stmt.table_name +
                                  "'");
        }
        target_col_indices.push_back(static_cast<uint32_t>(*ci));
    }

    const bool is_composite = !stmt.is_fulltext && target_col_indices.size() > 1;
    const DataType key_type = stmt.is_fulltext
                                  ? DataType::VARCHAR
                                  : (is_composite ? DataType::BLOB
                                                  : table->columns[target_col_indices[0]].type);
    const bool eff_unique = stmt.is_fulltext ? false : stmt.unique;
    auto tree_res = index::BPlusTree::create(buffer_pool_, key_type, eff_unique, txn_manager_, txn);
    if (!tree_res) {
        return std::unexpected(tree_res.error());
    }
    index::BPlusTree tree = std::move(*tree_res);

    IndexInfo info{};
    info.name = stmt.index_name;
    info.table_name = table->name;
    info.column_name = table->columns[target_col_indices[0]].name;
    info.column_index = target_col_indices[0];
    info.key_type = key_type;
    info.root_page_id = tree.root_page_id();
    info.is_unique = eff_unique;
    info.is_fulltext = stmt.is_fulltext;
    if (is_composite) {
        info.column_indices = target_col_indices;
        for (uint32_t ci : target_col_indices) {
            info.column_names.push_back(table->columns[ci].name);
        }
    }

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
        if (info.is_fulltext) {
            const uint32_t ci = info.column_index;
            if (ci < (*row)->size() && !is_null((**row)[ci])) {
                if (auto ins = index::FtsIndex::index_document(
                        tree, value_to_string((**row)[ci]), scan.last_rid(), txn);
                    !ins) {
                    return std::unexpected(ins.error());
                }
            }
            continue;
        }
        auto key_opt = extract_index_key(info, **row);
        if (!key_opt.has_value()) {
            continue;
        }
        if (auto ins = tree.insert(*key_opt, scan.last_rid(), txn); !ins) {
            if (ins.error().code == ErrorCode::DuplicateKey) {
                return make_error(ErrorCode::ConstraintViolation, ins.error().message);
            }
            return std::unexpected(ins.error());
        }
    }
    info.root_page_id = tree.root_page_id();
    if (auto added = catalog_->add_index(table->name, std::move(info), txn); !added) {
        return std::unexpected(added.error());
    }

    QueryResult res{};
    res.message =
        "Created index '" + stmt.index_name + "' on " + table->name + "(" + stmt.column_name + ")";
    return res;
}

Result<QueryResult> QueryEngine::exec_create_view(const CreateViewStmt& stmt,
                                                  transaction::Transaction* txn)
{
    if (auth::is_internal_table(stmt.view_name)) {
        return make_error(ErrorCode::PermissionDenied,
                          "Cannot create view with reserved internal name: " + stmt.view_name);
    }
    if (stmt.if_not_exists && catalog_->get_view(stmt.view_name).has_value()) {
        QueryResult res{};
        res.message = "View '" + stmt.view_name + "' already exists";
        return res;
    }
    if (auto r = catalog_->create_view(ViewInfo{stmt.view_name, stmt.select_sql}, stmt.or_replace,
                                       txn);
        !r) {
        return std::unexpected(r.error());
    }
    QueryResult res{};
    res.message = "Created view '" + stmt.view_name + "'";
    return res;
}

Result<QueryResult> QueryEngine::exec_drop_view(const DropViewStmt& stmt,
                                                transaction::Transaction* txn)
{
    if (!catalog_->get_view(stmt.view_name).has_value()) {
        if (stmt.if_exists) {
            QueryResult res{};
            res.message = "View '" + stmt.view_name + "' does not exist";
            return res;
        }
        return make_error(ErrorCode::SemanticError, "View does not exist: " + stmt.view_name);
    }
    if (auto r = catalog_->drop_view(stmt.view_name, txn); !r) {
        return std::unexpected(r.error());
    }
    QueryResult res{};
    res.message = "Dropped view '" + stmt.view_name + "'";
    return res;
}

Result<QueryResult> QueryEngine::exec_create_trigger(const CreateTriggerStmt& stmt,
                                                     transaction::Transaction* txn)
{
    if (catalog_->get_table(stmt.table_name) == nullptr) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist for trigger: " + stmt.table_name);
    }
    auto parsed = Parser::parse_sql(stmt.body_sql);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    TriggerInfo info{stmt.trigger_name, stmt.table_name, stmt.timing, stmt.event, stmt.body_sql};
    if (auto r = catalog_->create_trigger(std::move(info), txn); !r) {
        return std::unexpected(r.error());
    }
    QueryResult res{};
    res.message = "Created trigger '" + stmt.trigger_name + "'";
    return res;
}

Result<QueryResult> QueryEngine::exec_drop_trigger(const DropTriggerStmt& stmt,
                                                   transaction::Transaction* txn)
{
    if (!catalog_->get_trigger(stmt.trigger_name).has_value()) {
        if (stmt.if_exists) {
            QueryResult res{};
            res.message = "Trigger '" + stmt.trigger_name + "' does not exist";
            return res;
        }
        return make_error(ErrorCode::SemanticError,
                          "Trigger does not exist: " + stmt.trigger_name);
    }
    if (auto r = catalog_->drop_trigger(stmt.trigger_name, txn); !r) {
        return std::unexpected(r.error());
    }
    QueryResult res{};
    res.message = "Dropped trigger '" + stmt.trigger_name + "'";
    return res;
}

TriggerRunner QueryEngine::make_trigger_runner(transaction::Transaction* txn)
{
    return [this, txn](TriggerTiming timing, TriggerEvent event, const TableInfo& tbl,
                       const Tuple* old_row, const Tuple* new_row) -> Result<void> {
        const auto trigs = catalog_->triggers_for(tbl.name, timing, event);
        if (trigs.empty()) {
            return {};
        }
        static constexpr std::size_t kMaxTriggerDepth = 8;
        if (trigger_depth_ >= kMaxTriggerDepth) {
            return make_error(ErrorCode::SemanticError,
                              "Trigger recursion depth exceeded (max " +
                                  std::to_string(kMaxTriggerDepth) + ")");
        }
        struct DepthGuard {
            std::size_t& d;
            explicit DepthGuard(std::size_t& ref) : d(ref) { ++d; }
            ~DepthGuard() { --d; }
        } guard(trigger_depth_);

        TableInfo old_schema{};
        old_schema.name = "old";
        old_schema.columns = tbl.columns;
        for (auto& c : old_schema.columns) c.table_qualifier = "old";

        TableInfo new_schema{};
        new_schema.name = "new";
        new_schema.columns = tbl.columns;
        for (auto& c : new_schema.columns) c.table_qualifier = "new";

        OuterRowContext old_ctx{&old_schema, old_row, nullptr};
        OuterRowContext new_ctx{&new_schema, new_row, old_row ? &old_ctx : nullptr};
        const OuterRowContext* root_outer =
            (new_row != nullptr) ? &new_ctx : (old_row != nullptr ? &old_ctx : nullptr);

        for (const auto& tr : trigs) {
            auto stmts = Parser::parse_sql(tr.body_sql);
            if (!stmts) return std::unexpected(stmts.error());
            for (const auto& sub_stmt : *stmts) {
                auto r = execute_statement(sub_stmt, txn, nullptr, root_outer);
                if (!r) return std::unexpected(r.error());
            }
        }
        return {};
    };
}

Result<QueryResult> QueryEngine::exec_insert(const InsertStmt& stmt,
                                             transaction::Transaction* txn,
                                             const std::vector<Value>* params,
                                             const OuterRowContext* outer_ctx)
{
    auto table = catalog_->get_table(stmt.table_name);
    if (table == nullptr) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + stmt.table_name);
    }

    const bool has_triggers =
        !catalog_->triggers_for(table->name, TriggerTiming::BEFORE, TriggerEvent::INSERT).empty() ||
        !catalog_->triggers_for(table->name, TriggerTiming::AFTER, TriggerEvent::INSERT).empty();
    transaction::Transaction* eff_txn = txn;
    bool owns_txn = false;
    if (eff_txn == nullptr && has_triggers && txn_manager_ != nullptr) {
        auto bt = txn_manager_->begin();
        if (!bt) return std::unexpected(bt.error());
        eff_txn = *bt;
        owns_txn = true;
    }

    TriggerRunner runner = has_triggers ? make_trigger_runner(eff_txn) : TriggerRunner{};
    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, eff_txn, params);
    ctx.outer_ctx = outer_ctx;
    ctx.trigger_runner = has_triggers ? &runner : nullptr;
    InsertExecutor exec(ctx, table, stmt);
    if (auto r = exec.init(); !r) {
        if (owns_txn) (void)txn_manager_->abort(*eff_txn);
        return std::unexpected(r.error());
    }
    auto out = exec.next();
    if (!out) {
        if (owns_txn) (void)txn_manager_->abort(*eff_txn);
        return std::unexpected(out.error());
    }
    if (owns_txn) {
        if (auto cr = txn_manager_->commit(*eff_txn); !cr) {
            return std::unexpected(cr.error());
        }
    }

    QueryResult res{};
    res.affected_rows = exec.affected_rows();
    res.message = "Inserted " + std::to_string(res.affected_rows) + " row(s)";
    if (!stmt.returning.empty()) {
        if (auto rr = apply_returning_projection(table, stmt.returning, exec.returning_rows(),
                                                 params, res);
            !rr) {
            return std::unexpected(rr.error());
        }
    }
    return res;
}

Result<QueryResult> QueryEngine::exec_select(const SelectStmt& stmt,
                                             transaction::Transaction* txn,
                                             const std::vector<Value>* params,
                                             const OuterRowContext* outer_ctx)
{
    if (expr_tree_has_match_call(stmt)) {
        const std::string tbl_name =
            stmt.from_table.has_value() ? stmt.from_table->table_name : stmt.table_name;
        if (!tbl_name.empty()) {
            if (auto tbl = catalog_->get_table(tbl_name); tbl != nullptr) {
                FtsEvalCache cache;
                cache.table = tbl;
                cache.ctx.buffer_pool = buffer_pool_;
                cache.ctx.catalog = catalog_;
                cache.ctx.txn_manager = txn_manager_;
                cache.ctx.txn = txn;
                if (txn_manager_ != nullptr) {
                    cache.ctx.snapshot = (txn != nullptr) ? txn_manager_->refresh_snapshot(*txn)
                                                          : txn_manager_->current_snapshot();
                }
                cache.ctx.params = params;
                cache.ctx.outer_ctx = outer_ctx;
                cache.ctx.work_mem_bytes = work_mem_bytes_;
                cache.ctx.temp_dir = temp_dir_;
                for (std::size_t i = 0; i < tbl->indexes.size(); ++i) {
                    if (tbl->indexes[i].is_fulltext) {
                        cache.fts_index_pos = i;
                        if (!tbl->indexes[i].column_indices.empty()) {
                            cache.fts_col_idx = tbl->indexes[i].column_indices[0];
                        } else if (auto cidx = tbl->find_column(tbl->indexes[i].column_name);
                                   cidx.has_value()) {
                            cache.fts_col_idx = *cidx;
                        }
                        break;
                    }
                }
                cache.init_corpus_stats();
                ScopedFtsEvalCache guard(&cache);
                return exec_select_with_ctes(stmt, txn, params, nullptr, nullptr, outer_ctx);
            }
        }
    }
    return exec_select_with_ctes(stmt, txn, params, nullptr, nullptr, outer_ctx);
}

namespace {

void collect_aggregates_from_expr(const Expr& expr,
                                  std::vector<const FunctionCallExpr*>& out,
                                  std::unordered_set<std::string>& seen_names)
{
    std::visit(
        [&](const auto& node) {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, FunctionCallExpr>) {
                if (node.window_spec.has_value()) {
                    for (const auto& a : node.args) {
                        if (a) collect_aggregates_from_expr(*a, out, seen_names);
                    }
                    for (const auto& p : node.window_spec->partition_by) {
                        if (p) collect_aggregates_from_expr(*p, out, seen_names);
                    }
                    for (const auto& ob : node.window_spec->order_by) {
                        if (ob.expr) collect_aggregates_from_expr(*ob.expr, out, seen_names);
                    }
                    return;
                }
                if (is_aggregate_function(node.name)) {
                    const std::string key = expr_display_name(expr);
                    if (seen_names.insert(key).second) {
                        out.push_back(&node);
                    }
                    return;
                }
                for (const auto& a : node.args) {
                    if (a) collect_aggregates_from_expr(*a, out, seen_names);
                }
            } else if constexpr (std::is_same_v<N, UnaryExpr>) {
                if (node.operand) collect_aggregates_from_expr(*node.operand, out, seen_names);
            } else if constexpr (std::is_same_v<N, BinaryExpr>) {
                if (node.left) collect_aggregates_from_expr(*node.left, out, seen_names);
                if (node.right) collect_aggregates_from_expr(*node.right, out, seen_names);
            } else if constexpr (std::is_same_v<N, CastExpr>) {
                if (node.expr) collect_aggregates_from_expr(*node.expr, out, seen_names);
            } else if constexpr (std::is_same_v<N, CaseExpr>) {
                if (node.operand) collect_aggregates_from_expr(*node.operand, out, seen_names);
                for (const auto& br : node.branches) {
                    if (br.when_expr) collect_aggregates_from_expr(*br.when_expr, out, seen_names);
                    if (br.then_expr) collect_aggregates_from_expr(*br.then_expr, out, seen_names);
                }
                if (node.else_expr) collect_aggregates_from_expr(*node.else_expr, out, seen_names);
            } else if constexpr (std::is_same_v<N, InListExpr>) {
                if (node.expr) collect_aggregates_from_expr(*node.expr, out, seen_names);
                for (const auto& it : node.list) {
                    if (it) collect_aggregates_from_expr(*it, out, seen_names);
                }
            } else if constexpr (std::is_same_v<N, BetweenExpr>) {
                if (node.expr) collect_aggregates_from_expr(*node.expr, out, seen_names);
                if (node.low) collect_aggregates_from_expr(*node.low, out, seen_names);
                if (node.high) collect_aggregates_from_expr(*node.high, out, seen_names);
            }
        },
        expr.node);
}

// Collects window FunctionCallExpr nodes (those with OVER (...)).
void collect_windows_from_expr(const Expr& expr, std::vector<const Expr*>& out,
                               std::unordered_set<std::string>& seen_names)
{
    std::visit(
        [&](const auto& node) {
            using N = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<N, FunctionCallExpr>) {
                if (node.window_spec.has_value()) {
                    const std::string key = expr_display_name(expr);
                    if (seen_names.insert(key).second) {
                        out.push_back(&expr);
                    }
                    return;
                }
                for (const auto& a : node.args) {
                    if (a) collect_windows_from_expr(*a, out, seen_names);
                }
            } else if constexpr (std::is_same_v<N, UnaryExpr>) {
                if (node.operand) collect_windows_from_expr(*node.operand, out, seen_names);
            } else if constexpr (std::is_same_v<N, BinaryExpr>) {
                if (node.left) collect_windows_from_expr(*node.left, out, seen_names);
                if (node.right) collect_windows_from_expr(*node.right, out, seen_names);
            } else if constexpr (std::is_same_v<N, CastExpr>) {
                if (node.expr) collect_windows_from_expr(*node.expr, out, seen_names);
            } else if constexpr (std::is_same_v<N, CaseExpr>) {
                if (node.operand) collect_windows_from_expr(*node.operand, out, seen_names);
                for (const auto& br : node.branches) {
                    if (br.when_expr) collect_windows_from_expr(*br.when_expr, out, seen_names);
                    if (br.then_expr) collect_windows_from_expr(*br.then_expr, out, seen_names);
                }
                if (node.else_expr) collect_windows_from_expr(*node.else_expr, out, seen_names);
            } else if constexpr (std::is_same_v<N, InListExpr>) {
                if (node.expr) collect_windows_from_expr(*node.expr, out, seen_names);
                for (const auto& it : node.list) {
                    if (it) collect_windows_from_expr(*it, out, seen_names);
                }
            } else if constexpr (std::is_same_v<N, BetweenExpr>) {
                if (node.expr) collect_windows_from_expr(*node.expr, out, seen_names);
                if (node.low) collect_windows_from_expr(*node.low, out, seen_names);
                if (node.high) collect_windows_from_expr(*node.high, out, seen_names);
            }
        },
        expr.node);
}

// Checks if an expression references only columns resolvable in `schema`.
bool expr_belongs_to_schema(const Expr& expr, const TableInfo& schema)
{
    if (const auto* cr = std::get_if<ColumnRefExpr>(&expr.node)) {
        return schema.resolve_column(cr->table_name, cr->column_name).has_value();
    }
    return false;
}

std::shared_ptr<TableInfo> clone_with_qualifier(const TableInfo& src, std::string_view qualifier)
{
    auto copy = std::make_shared<TableInfo>(src);
    const std::string q = qualifier.empty() ? copy->name : std::string(qualifier);
    for (auto& col : copy->columns) {
        if (col.table_qualifier.empty() || !qualifier.empty()) {
            col.table_qualifier = q;
        }
    }
    return copy;
}

std::shared_ptr<TableInfo> merge_schemas(const TableInfo& left, const TableInfo& right)
{
    auto merged = std::make_shared<TableInfo>();
    merged->name = left.name + "_" + right.name;
    merged->columns.reserve(left.columns.size() + right.columns.size());
    for (const auto& c : left.columns) {
        merged->columns.push_back(c);
    }
    for (const auto& c : right.columns) {
        merged->columns.push_back(c);
    }
    return merged;
}

} // namespace

Result<QueryEngine::BuiltSelectPlan> QueryEngine::build_select_executor(
    const SelectStmt& stmt, transaction::Transaction* txn, const std::vector<Value>* params,
    const CteMap* outer_ctes, std::vector<std::string>* active_views, bool skip_outer_clauses,
    bool defer_init, const OuterRowContext* outer_ctx)
{
    std::vector<std::string> local_active_views;
    if (active_views == nullptr) {
        active_views = &local_active_views;
    }

    auto local_ctes = std::make_shared<CteMap>();
    if (outer_ctes != nullptr) {
        *local_ctes = *outer_ctes;
    }

    std::shared_ptr<std::vector<Value>> owned_params;
    const std::vector<Value>* eff_params = params;
    if (params != nullptr) {
        owned_params = std::make_shared<std::vector<Value>>(*params);
        eff_params = owned_params.get();
    }

    // Materialize WITH CTEs in order (later CTEs may reference earlier ones).
    for (const auto& cte : stmt.ctes) {
        auto cte_res = exec_select_with_ctes(*cte.query, txn, eff_params, local_ctes.get(),
                                             active_views, outer_ctx);
        if (!cte_res) return std::unexpected(cte_res.error());
        auto cte_schema = std::make_shared<TableInfo>();
        cte_schema->name = cte.name;
        for (const auto& col_name : cte_res->columns) {
            ColumnDef cd{};
            cd.name = col_name;
            cd.table_qualifier = cte.name;
            cte_schema->columns.push_back(std::move(cd));
        }
        (*local_ctes)[to_lower_ascii(cte.name)] =
            CteEntry{std::move(cte_schema), std::move(cte_res->rows)};
    }

    auto sub_eval = std::make_shared<SubqueryEvaluator>();
    std::weak_ptr<CteMap> weak_ctes = local_ctes;
    *sub_eval = [this, txn, eff_params, weak_ctes](
                    const SelectStmt& sub, const OuterRowContext* row_outer) -> Result<QueryResult> {
        auto ctes_locked = weak_ctes.lock();
        return this->exec_select_with_ctes(sub, txn, eff_params,
                                           ctes_locked ? ctes_locked.get() : nullptr, nullptr,
                                           row_outer);
    };

    // Compound query: UNION / INTERSECT / EXCEPT evaluated left-to-right.
    if (!skip_outer_clauses && !stmt.set_ops.empty()) {
        std::vector<std::shared_ptr<void>> keepalives;
        auto left_built = build_select_executor(stmt, txn, eff_params, local_ctes.get(),
                                                active_views, /*skip_outer_clauses=*/true,
                                                /*defer_init=*/true, outer_ctx);
        if (!left_built) return std::unexpected(left_built.error());
        bool used_index = left_built->used_index;
        std::unique_ptr<Executor> combined = std::move(left_built->plan);
        keepalives.push_back(left_built->ctes);
        keepalives.push_back(left_built->subquery_eval);
        keepalives.push_back(left_built->owned_params);
        keepalives.insert(keepalives.end(), left_built->keepalives.begin(),
                          left_built->keepalives.end());

        // Capture leftmost SELECT output column names before wrapping in SetOpExecutor.
        std::vector<std::string> left_col_names = combined->output_columns();

        for (const auto& so : stmt.set_ops) {
            if (so.rhs == nullptr) continue;
            auto right_built = build_select_executor(*so.rhs, txn, eff_params, local_ctes.get(),
                                                     active_views, /*skip_outer_clauses=*/true,
                                                     /*defer_init=*/true, outer_ctx);
            if (!right_built) return std::unexpected(right_built.error());
            used_index = used_index || right_built->used_index;
            keepalives.push_back(right_built->ctes);
            keepalives.push_back(right_built->subquery_eval);
            keepalives.push_back(right_built->owned_params);
            keepalives.insert(keepalives.end(), right_built->keepalives.begin(),
                              right_built->keepalives.end());
            combined = std::make_unique<SetOpExecutor>(so.op, std::move(combined),
                                                       std::move(right_built->plan));
        }

        if (!stmt.order_by.empty()) {
            auto out_schema = std::make_shared<TableInfo>();
            for (const auto& cn : left_col_names) {
                ColumnDef cd{};
                cd.name = cn;
                out_schema->columns.push_back(std::move(cd));
            }
            combined = std::make_unique<SortExecutor>(std::move(combined), out_schema,
                                                      &stmt.order_by, eff_params, sub_eval.get(),
                                                      nullptr, work_mem_bytes_, temp_dir_);
        }
        if (stmt.limit.has_value() || stmt.offset.has_value()) {
            combined = std::make_unique<LimitExecutor>(std::move(combined), stmt.limit,
                                                       stmt.offset.value_or(0));
        }
        if (!defer_init) {
            if (auto r = combined->init(); !r) {
                return std::unexpected(r.error());
            }
        }
        BuiltSelectPlan built{};
        built.plan = std::move(combined);
        built.used_index = used_index;
        built.ctes = std::move(local_ctes);
        built.subquery_eval = std::move(sub_eval);
        built.owned_params = std::move(owned_params);
        built.keepalives = std::move(keepalives);
        return built;
    }

    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn, eff_params,
                                         sub_eval.get(), work_mem_bytes_, temp_dir_);
    ctx.outer_ctx = outer_ctx;
    bool used_index = false;
    bool order_by_satisfied = false;

    // Collect aggregate functions from SELECT, HAVING, and ORDER BY upfront so optimizer knows.
    std::vector<const FunctionCallExpr*> aggregates;
    std::unordered_set<std::string> seen_agg_names;
    for (const auto& item : stmt.select_list) {
        if (!item.is_star && item.expr != nullptr) {
            collect_aggregates_from_expr(*item.expr, aggregates, seen_agg_names);
        }
    }
    if (stmt.having_clause != nullptr) {
        collect_aggregates_from_expr(*stmt.having_clause, aggregates, seen_agg_names);
    }
    for (const auto& ob : stmt.order_by) {
        if (ob.expr != nullptr) {
            collect_aggregates_from_expr(*ob.expr, aggregates, seen_agg_names);
        }
    }
    const bool has_agg =
        !stmt.group_by.empty() || !aggregates.empty() || stmt.having_clause != nullptr;

    auto open_table_ref = [&](const TableRef& ref, const Expr* pushdown_where,
                              bool allow_scan_opt)
        -> Result<std::pair<std::unique_ptr<Executor>, std::shared_ptr<const TableInfo>>> {
        if (ref.subquery != nullptr) {
            auto sub_res = exec_select_with_ctes(*ref.subquery, txn, eff_params, local_ctes.get(),
                                                 active_views);
            if (!sub_res) return std::unexpected(sub_res.error());
            auto sub_schema = std::make_shared<TableInfo>();
            sub_schema->name = ref.alias;
            for (const auto& col_name : sub_res->columns) {
                ColumnDef cd{};
                cd.name = col_name;
                cd.table_qualifier = ref.alias;
                sub_schema->columns.push_back(std::move(cd));
            }
            std::unique_ptr<Executor> scan = std::make_unique<MaterializedScanExecutor>(
                std::move(sub_res->columns), std::move(sub_res->rows));
            if (pushdown_where != nullptr) {
                scan = std::make_unique<FilterExecutor>(std::move(scan), sub_schema, pushdown_where,
                                                        eff_params, sub_eval.get(), outer_ctx);
            }
            return std::make_pair(std::move(scan), std::shared_ptr<const TableInfo>(sub_schema));
        }

        const std::string lower_name = to_lower_ascii(ref.table_name);
        if (auto it = local_ctes->find(lower_name); it != local_ctes->end()) {
            auto schema = clone_with_qualifier(*it->second.schema,
                                               ref.alias.empty() ? ref.table_name : ref.alias);
            std::vector<std::string> col_names;
            col_names.reserve(schema->columns.size());
            for (const auto& c : schema->columns) col_names.push_back(c.name);
            std::unique_ptr<Executor> scan =
                std::make_unique<MaterializedScanExecutor>(std::move(col_names), it->second.rows);
            if (pushdown_where != nullptr) {
                scan = std::make_unique<FilterExecutor>(std::move(scan), schema, pushdown_where,
                                                        eff_params, sub_eval.get(), outer_ctx);
            }
            return std::make_pair(std::move(scan), std::shared_ptr<const TableInfo>(schema));
        }

        auto table = catalog_->get_table(ref.table_name);
        if (table == nullptr) {
            if (auto view = catalog_->get_view(ref.table_name); view.has_value()) {
                static constexpr std::size_t kMaxViewDepth = 16;
                if (active_views->size() >= kMaxViewDepth ||
                    std::find(active_views->begin(), active_views->end(), lower_name) !=
                        active_views->end()) {
                    return make_error(ErrorCode::SemanticError,
                                      "Recursive or overly nested view detected: " + view->name);
                }
                auto parsed = Parser::parse_single(view->select_sql);
                if (!parsed) return std::unexpected(parsed.error());
                auto* vsel = std::get_if<SelectStmt>(&*parsed);
                if (vsel == nullptr) {
                    return make_error(ErrorCode::SemanticError,
                                      "View '" + view->name +
                                          "' does not contain a SELECT statement");
                }
                active_views->push_back(lower_name);
                auto sub_res = exec_select_with_ctes(*vsel, txn, nullptr, local_ctes.get(),
                                                     active_views);
                active_views->pop_back();
                if (!sub_res) return std::unexpected(sub_res.error());
                const std::string qualifier = ref.alias.empty() ? view->name : ref.alias;
                auto sub_schema = std::make_shared<TableInfo>();
                sub_schema->name = qualifier;
                for (const auto& col_name : sub_res->columns) {
                    ColumnDef cd{};
                    cd.name = col_name;
                    cd.table_qualifier = qualifier;
                    sub_schema->columns.push_back(std::move(cd));
                }
                std::unique_ptr<Executor> scan = std::make_unique<MaterializedScanExecutor>(
                    std::move(sub_res->columns), std::move(sub_res->rows));
                if (pushdown_where != nullptr) {
                    scan = std::make_unique<FilterExecutor>(std::move(scan), sub_schema,
                                                            pushdown_where, eff_params,
                                                            sub_eval.get());
                }
                return std::make_pair(std::move(scan),
                                      std::shared_ptr<const TableInfo>(sub_schema));
            }
            return make_error(ErrorCode::SemanticError,
                              "Table does not exist: " + ref.table_name);
        }
        auto aliased_schema =
            clone_with_qualifier(*table, ref.alias.empty() ? table->name : ref.alias);
        if (allow_scan_opt) {
            auto scan = build_scan_executor(ctx, aliased_schema, pushdown_where, used_index,
                                            &stmt.select_list, &stmt.order_by, stmt.limit, has_agg,
                                            stmt.distinct, &order_by_satisfied);
            return std::make_pair(std::move(scan), std::shared_ptr<const TableInfo>(aliased_schema));
        }
        std::unique_ptr<Executor> scan = std::make_unique<SeqScanExecutor>(ctx, aliased_schema);
        return std::make_pair(std::move(scan), std::shared_ptr<const TableInfo>(aliased_schema));
    };

    Optimizer opt(stats_catalog_);
    std::unique_ptr<Executor> plan;
    std::shared_ptr<const TableInfo> current_schema;

    if (!stmt.from_table.has_value() && stmt.table_name.empty()) {
        // SELECT without FROM: evaluate expressions over 1 synthetic empty row.
        auto empty_schema = std::make_shared<TableInfo>();
        current_schema = empty_schema;
        plan = std::make_unique<MaterializedScanExecutor>(std::vector<std::string>{},
                                                          std::vector<Tuple>{Tuple{}});
        if (stmt.where_clause != nullptr) {
            plan = std::make_unique<FilterExecutor>(std::move(plan), current_schema,
                                                    stmt.where_clause.get(), eff_params,
                                                    sub_eval.get(), outer_ctx);
        }
    } else {
        TableRef primary_ref{};
        if (stmt.from_table.has_value()) {
            primary_ref.table_name = stmt.from_table->table_name;
            primary_ref.alias = stmt.from_table->alias;
        } else {
            primary_ref.table_name = stmt.table_name;
        }
        const TableRef& ref_to_use = stmt.from_table.has_value() ? *stmt.from_table : primary_ref;
        const bool single_table = stmt.joins.empty();

        if (single_table) {
            auto base = open_table_ref(ref_to_use, stmt.where_clause.get(), /*allow_scan_opt=*/true);
            if (!base) return std::unexpected(base.error());
            plan = std::move(base->first);
            current_schema = std::move(base->second);
        } else {
            // Check whether SELECT * is present (keep declared join column order if so).
            bool has_star = false;
            for (const auto& si : stmt.select_list) {
                if (si.is_star) {
                    has_star = true;
                    break;
                }
            }

            // Open all table references once to inspect schemas & stats for DP join ordering.
            struct OpenedRef {
                std::unique_ptr<Executor> exec;
                std::shared_ptr<const TableInfo> schema;
                double est_rows{CostConstants::DEFAULT_ROW_COUNT};
                double scan_cost{CostConstants::DEFAULT_PAGE_COUNT};
            };

            auto open_ref_with_stats = [&](const TableRef& r) -> Result<OpenedRef> {
                auto opened = open_table_ref(r, nullptr, /*allow_scan_opt=*/false);
                if (!opened) return std::unexpected(opened.error());
                OpenedRef o{};
                o.exec = std::move(opened->first);
                o.schema = std::move(opened->second);
                o.est_rows = opt.estimate_table_rows(*o.schema);
                o.scan_cost = opt.estimate_table_pages(*o.schema) * CostConstants::SEQ_PAGE_COST +
                              o.est_rows * CostConstants::CPU_TUPLE_COST;
                return o;
            };

            // Partition at LEFT/RIGHT outer join boundaries (outer joins act as barriers).
            std::size_t j_idx = 0;
            auto first_opened = open_ref_with_stats(ref_to_use);
            if (!first_opened) return std::unexpected(first_opened.error());

            std::vector<OpenedRef> current_block;
            current_block.push_back(std::move(*first_opened));
            std::vector<const Expr*> block_on_conds;

            auto flush_inner_block = [&]() -> Result<void> {
                if (current_block.empty()) return {};
                std::vector<std::size_t> order;
                order.reserve(current_block.size());
                if (!has_star && current_block.size() >= 2 && plan == nullptr) {
                    std::vector<JoinNode> nodes;
                    nodes.reserve(current_block.size());
                    for (std::size_t i = 0; i < current_block.size(); ++i) {
                        nodes.push_back(JoinNode{i, current_block[i].est_rows,
                                                 current_block[i].scan_cost});
                    }
                    std::vector<JoinEdge> edges;
                    for (const Expr* cond : block_on_conds) {
                        if (cond == nullptr) continue;
                        if (const auto* bin = std::get_if<BinaryExpr>(&cond->node);
                            bin != nullptr && bin->op == BinaryOp::EQ && bin->left && bin->right) {
                            int lnode = -1;
                            int rnode = -1;
                            for (std::size_t i = 0; i < current_block.size(); ++i) {
                                if (lnode < 0 &&
                                    expr_belongs_to_schema(*bin->left, *current_block[i].schema)) {
                                    lnode = static_cast<int>(i);
                                }
                                if (rnode < 0 &&
                                    expr_belongs_to_schema(*bin->right, *current_block[i].schema)) {
                                    rnode = static_cast<int>(i);
                                }
                            }
                            if (lnode >= 0 && rnode >= 0 && lnode != rnode) {
                                const double sel = opt.estimate_join_selectivity(
                                    *current_block[static_cast<std::size_t>(lnode)].schema,
                                    bin->left.get(),
                                    *current_block[static_cast<std::size_t>(rnode)].schema,
                                    bin->right.get());
                                edges.push_back(JoinEdge{static_cast<std::size_t>(lnode),
                                                         static_cast<std::size_t>(rnode), sel,
                                                         true});
                            }
                        }
                    }
                    order = opt.order_inner_joins_dp(nodes, edges);
                } else {
                    for (std::size_t i = 0; i < current_block.size(); ++i) {
                        order.push_back(i);
                    }
                }

                std::vector<const Expr*> remaining_conds = block_on_conds;
                double cur_rows = 1.0;
                for (std::size_t pos = 0; pos < order.size(); ++pos) {
                    auto& right_item = current_block[order[pos]];
                    if (plan == nullptr) {
                        plan = std::move(right_item.exec);
                        current_schema = std::move(right_item.schema);
                        cur_rows = right_item.est_rows;
                        continue;
                    }
                    auto combined_schema = merge_schemas(*current_schema, *right_item.schema);

                    // Pick an applicable ON condition connecting current_schema & right_item.schema.
                    const Expr* chosen_on = nullptr;
                    std::size_t chosen_idx = remaining_conds.size();
                    for (std::size_t ci = 0; ci < remaining_conds.size(); ++ci) {
                        const Expr* c = remaining_conds[ci];
                        if (c == nullptr) continue;
                        if (const auto* bin = std::get_if<BinaryExpr>(&c->node);
                            bin != nullptr && bin->op == BinaryOp::EQ && bin->left && bin->right) {
                            const bool match_lr =
                                expr_belongs_to_schema(*bin->left, *current_schema) &&
                                expr_belongs_to_schema(*bin->right, *right_item.schema);
                            const bool match_rl =
                                expr_belongs_to_schema(*bin->right, *current_schema) &&
                                expr_belongs_to_schema(*bin->left, *right_item.schema);
                            if (match_lr || match_rl) {
                                chosen_on = c;
                                chosen_idx = ci;
                                break;
                            }
                        }
                    }
                    if (chosen_idx < remaining_conds.size()) {
                        remaining_conds.erase(remaining_conds.begin() +
                                              static_cast<std::ptrdiff_t>(chosen_idx));
                    }

                    const JoinType eff_type =
                        (chosen_on != nullptr) ? JoinType::INNER : JoinType::CROSS;
                    auto jchoice = opt.choose_join(eff_type, *current_schema, cur_rows,
                                                   *right_item.schema, right_item.est_rows,
                                                   chosen_on);
                    if (jchoice.strategy == JoinStrategy::HASH_JOIN &&
                        jchoice.left_key != nullptr && jchoice.right_key != nullptr) {
                        plan = std::make_unique<HashJoinExecutor>(
                            std::move(plan), std::move(right_item.exec), JoinType::INNER,
                            current_schema, right_item.schema, combined_schema, jchoice.left_key,
                            jchoice.right_key, nullptr, eff_params, sub_eval.get(),
                            jchoice.swap_build_probe);
                    } else {
                        plan = std::make_unique<NestedLoopJoinExecutor>(
                            std::move(plan), std::move(right_item.exec), eff_type, combined_schema,
                            current_schema->columns.size(), right_item.schema->columns.size(),
                            chosen_on, eff_params, sub_eval.get());
                    }
                    cur_rows = jchoice.cost.estimated_rows;
                    current_schema = std::move(combined_schema);
                }

                // Apply any remaining block ON conditions as residual filters.
                for (const Expr* rc : remaining_conds) {
                    if (rc != nullptr) {
                        plan = std::make_unique<FilterExecutor>(std::move(plan), current_schema, rc,
                                                                eff_params, sub_eval.get());
                    }
                }
                current_block.clear();
                block_on_conds.clear();
                return {};
            };

            while (j_idx < stmt.joins.size()) {
                const auto& j = stmt.joins[j_idx++];
                if (j.type == JoinType::INNER || j.type == JoinType::CROSS) {
                    auto ro = open_ref_with_stats(j.right);
                    if (!ro) return std::unexpected(ro.error());
                    current_block.push_back(std::move(*ro));
                    if (j.on_condition != nullptr) {
                        block_on_conds.push_back(j.on_condition.get());
                    }
                } else {
                    // Barrier: flush accumulated INNER/CROSS block, then execute LEFT/RIGHT join.
                    if (auto fl = flush_inner_block(); !fl) return std::unexpected(fl.error());
                    auto ro = open_ref_with_stats(j.right);
                    if (!ro) return std::unexpected(ro.error());
                    auto combined_schema = merge_schemas(*current_schema, *ro->schema);
                    const double cur_rows = opt.estimate_table_rows(*current_schema);
                    auto jchoice = opt.choose_join(j.type, *current_schema, cur_rows, *ro->schema,
                                                   ro->est_rows, j.on_condition.get());
                    if (jchoice.strategy == JoinStrategy::HASH_JOIN &&
                        jchoice.left_key != nullptr && jchoice.right_key != nullptr) {
                        plan = std::make_unique<HashJoinExecutor>(
                            std::move(plan), std::move(ro->exec), j.type, current_schema,
                            ro->schema, combined_schema, jchoice.left_key, jchoice.right_key,
                            nullptr, eff_params, sub_eval.get(), false);
                    } else {
                        plan = std::make_unique<NestedLoopJoinExecutor>(
                            std::move(plan), std::move(ro->exec), j.type, combined_schema,
                            current_schema->columns.size(), ro->schema->columns.size(),
                            j.on_condition.get(), eff_params, sub_eval.get());
                    }
                    current_schema = std::move(combined_schema);
                }
            }
            if (auto fl = flush_inner_block(); !fl) return std::unexpected(fl.error());
        }

        if (!single_table && stmt.where_clause != nullptr) {
            plan = std::make_unique<FilterExecutor>(std::move(plan), current_schema,
                                                    stmt.where_clause.get(), eff_params,
                                                    sub_eval.get());
        }
    }

    if (has_agg) {
        auto agg_exec = std::make_unique<HashAggregateExecutor>(
            std::move(plan), current_schema, &stmt.group_by, std::move(aggregates),
            stmt.having_clause.get(), eff_params, sub_eval.get());
        current_schema = agg_exec->output_schema();
        plan = std::move(agg_exec);
    }

    std::vector<const Expr*> window_exprs;
    std::unordered_set<std::string> seen_window_names;
    for (const auto& item : stmt.select_list) {
        if (!item.is_star && item.expr != nullptr) {
            collect_windows_from_expr(*item.expr, window_exprs, seen_window_names);
        }
    }
    for (const auto& ob : stmt.order_by) {
        if (ob.expr != nullptr) {
            collect_windows_from_expr(*ob.expr, window_exprs, seen_window_names);
        }
    }
    if (!window_exprs.empty()) {
        auto win_exec = std::make_unique<WindowExecutor>(
            std::move(plan), current_schema, std::move(window_exprs), eff_params, sub_eval.get());
        current_schema = win_exec->output_schema();
        plan = std::move(win_exec);
    }

    // Apply ORDER BY before projection unless already satisfied by an ordered IndexScan.
    if (!skip_outer_clauses && !stmt.order_by.empty() && !order_by_satisfied) {
        plan = std::make_unique<SortExecutor>(std::move(plan), current_schema, &stmt.order_by,
                                              eff_params, sub_eval.get(), &stmt.select_list,
                                              work_mem_bytes_, temp_dir_);
    }

    plan = std::make_unique<ProjectExecutor>(std::move(plan), current_schema, stmt.select_list,
                                             eff_params, sub_eval.get(), outer_ctx);

    if (stmt.distinct) {
        plan = std::make_unique<DistinctExecutor>(std::move(plan));
    }

    if (!skip_outer_clauses && (stmt.limit.has_value() || stmt.offset.has_value())) {
        plan = std::make_unique<LimitExecutor>(std::move(plan), stmt.limit,
                                               stmt.offset.value_or(0));
    }

    if (!defer_init) {
        if (auto r = plan->init(); !r) {
            return std::unexpected(r.error());
        }
    }

    BuiltSelectPlan built{};
    built.plan = std::move(plan);
    built.used_index = used_index;
    built.ctes = std::move(local_ctes);
    built.subquery_eval = std::move(sub_eval);
    built.owned_params = std::move(owned_params);
    return built;
}

Result<QueryResult> QueryEngine::exec_select_with_ctes(const SelectStmt& stmt,
                                                       transaction::Transaction* txn,
                                                       const std::vector<Value>* params,
                                                       const CteMap* outer_ctes,
                                                       std::vector<std::string>* active_views,
                                                       const OuterRowContext* outer_ctx)
{
    // Fast-path: vectorized ColumnBatch execution for eligible single-table sequential scans.
    if (outer_ctes == nullptr && outer_ctx == nullptr && stmt.ctes.empty() && stmt.set_ops.empty() &&
        !stmt.table_name.empty() && stmt.joins.empty() && !stmt.from_table.has_value() &&
        !stmt.distinct && stmt.having_clause == nullptr && stmt.order_by.empty()) {
        auto table = catalog_->get_table(stmt.table_name);
        if (table != nullptr) {
            ExecutionContext vctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn, params,
                                                  nullptr, work_mem_bytes_, temp_dir_);
            // Only dispatch when optimizer chooses SEQ_SCAN (don't bypass index scans!).
            Optimizer optimizer(stats_catalog_);
            const auto plan_choice = optimizer.choose_scan(
                *table, stmt.where_clause.get(), &stmt.select_list, &stmt.order_by, stmt.limit,
                !stmt.group_by.empty(), params, stmt.distinct);
            if (plan_choice.strategy == ScanStrategy::SEQ_SCAN) {
                if (auto vres = try_execute_vectorized(stmt, vctx, table, params); vres.has_value()) {
                    return std::move(*vres);
                }
            }
        }
    }

    auto built = build_select_executor(stmt, txn, params, outer_ctes, active_views, false, false,
                                       outer_ctx);
    if (!built) {
        return std::unexpected(built.error());
    }

    QueryResult res{};
    res.columns = built->plan->output_columns();
    res.used_index = built->used_index;

    Tuple scratch;
    while (true) {
        auto ok = built->plan->next_into(scratch);
        if (!ok) {
            return std::unexpected(ok.error());
        }
        if (!*ok) {
            break;
        }
        res.rows.push_back(scratch);
    }
    res.affected_rows = res.rows.size();
    return res;
}

Result<QueryResult> QueryEngine::exec_update(const UpdateStmt& stmt,
                                             transaction::Transaction* txn,
                                             const std::vector<Value>* params,
                                             const OuterRowContext* outer_ctx)
{
    auto table = catalog_->get_table(stmt.table_name);
    if (table == nullptr) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + stmt.table_name);
    }

    const bool has_triggers =
        !catalog_->triggers_for(table->name, TriggerTiming::BEFORE, TriggerEvent::UPDATE).empty() ||
        !catalog_->triggers_for(table->name, TriggerTiming::AFTER, TriggerEvent::UPDATE).empty();
    transaction::Transaction* eff_txn = txn;
    bool owns_txn = false;
    if (eff_txn == nullptr && has_triggers && txn_manager_ != nullptr) {
        auto bt = txn_manager_->begin();
        if (!bt) return std::unexpected(bt.error());
        eff_txn = *bt;
        owns_txn = true;
    }

    TriggerRunner runner = has_triggers ? make_trigger_runner(eff_txn) : TriggerRunner{};
    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, eff_txn, params);
    ctx.outer_ctx = outer_ctx;
    ctx.trigger_runner = has_triggers ? &runner : nullptr;
    bool used_index = false;
    auto scan = build_scan_executor(ctx, table, stmt.where_clause.get(), used_index);
    UpdateExecutor exec(ctx, table, std::move(scan), stmt);

    if (auto r = exec.init(); !r) {
        if (owns_txn) (void)txn_manager_->abort(*eff_txn);
        return std::unexpected(r.error());
    }
    auto out = exec.next();
    if (!out) {
        if (owns_txn) (void)txn_manager_->abort(*eff_txn);
        return std::unexpected(out.error());
    }
    if (owns_txn) {
        if (auto cr = txn_manager_->commit(*eff_txn); !cr) {
            return std::unexpected(cr.error());
        }
    }

    QueryResult res{};
    res.affected_rows = exec.affected_rows();
    res.used_index = used_index;
    res.message = "Updated " + std::to_string(res.affected_rows) + " row(s)";
    if (!stmt.returning.empty()) {
        if (auto rr = apply_returning_projection(table, stmt.returning, exec.returning_rows(),
                                                 params, res);
            !rr) {
            return std::unexpected(rr.error());
        }
    }
    return res;
}

Result<QueryResult> QueryEngine::exec_delete(const DeleteStmt& stmt,
                                             transaction::Transaction* txn,
                                             const std::vector<Value>* params,
                                             const OuterRowContext* outer_ctx)
{
    auto table = catalog_->get_table(stmt.table_name);
    if (table == nullptr) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + stmt.table_name);
    }

    const bool has_triggers =
        !catalog_->triggers_for(table->name, TriggerTiming::BEFORE, TriggerEvent::DELETE).empty() ||
        !catalog_->triggers_for(table->name, TriggerTiming::AFTER, TriggerEvent::DELETE).empty();
    transaction::Transaction* eff_txn = txn;
    bool owns_txn = false;
    if (eff_txn == nullptr && has_triggers && txn_manager_ != nullptr) {
        auto bt = txn_manager_->begin();
        if (!bt) return std::unexpected(bt.error());
        eff_txn = *bt;
        owns_txn = true;
    }

    TriggerRunner runner = has_triggers ? make_trigger_runner(eff_txn) : TriggerRunner{};
    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, eff_txn, params);
    ctx.outer_ctx = outer_ctx;
    ctx.trigger_runner = has_triggers ? &runner : nullptr;
    bool used_index = false;
    auto scan = build_scan_executor(ctx, table, stmt.where_clause.get(), used_index);
    DeleteExecutor exec(ctx, table, std::move(scan));

    if (auto r = exec.init(); !r) {
        if (owns_txn) (void)txn_manager_->abort(*eff_txn);
        return std::unexpected(r.error());
    }
    auto out = exec.next();
    if (!out) {
        if (owns_txn) (void)txn_manager_->abort(*eff_txn);
        return std::unexpected(out.error());
    }
    if (owns_txn) {
        if (auto cr = txn_manager_->commit(*eff_txn); !cr) {
            return std::unexpected(cr.error());
        }
    }

    QueryResult res{};
    res.affected_rows = exec.affected_rows();
    res.used_index = used_index;
    res.message = "Deleted " + std::to_string(res.affected_rows) + " row(s)";
    if (!stmt.returning.empty()) {
        if (auto rr = apply_returning_projection(table, stmt.returning, exec.returning_rows(),
                                                 params, res);
            !rr) {
            return std::unexpected(rr.error());
        }
    }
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
                            auto key_opt = extract_index_key(table->indexes[idx_pos], *tup);
                            if (key_opt.has_value()) {
                                auto tree = open_index_tree(vac_ctx, table.get(), idx_pos);
                                (void)tree.remove(*key_opt, RID{pid, sid}, vac_txn);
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

Result<void> QueryEngine::load_stats_from_storage()
{
    if (stats_catalog_ == nullptr) {
        return {};
    }
    stats_catalog_->clear();
    auto stats_tbl = catalog_->get_table(auth::kStatsTableName);
    if (stats_tbl == nullptr) {
        return {};
    }

    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, nullptr);
    SeqScanExecutor scan(ctx, stats_tbl);
    if (auto r = scan.init(); !r) {
        return r;
    }

    std::unordered_map<std::string, TableStats> loaded;
    while (true) {
        auto row_opt = scan.next();
        if (!row_opt) {
            return std::unexpected(row_opt.error());
        }
        if (!row_opt->has_value()) {
            break;
        }
        const auto& row = **row_opt;
        if (row.size() < 10) {
            continue;
        }
        const auto* tname = std::get_if<std::string>(&row[0]);
        const auto* cname = std::get_if<std::string>(&row[1]);
        const auto* rcount = std::get_if<int64_t>(&row[2]);
        const auto* pcount = std::get_if<int64_t>(&row[3]);
        const auto* ncount = std::get_if<int64_t>(&row[4]);
        const auto* ndv = std::get_if<int64_t>(&row[5]);
        if (!tname || !cname || !rcount || !pcount || !ncount || !ndv) {
            continue;
        }

        const std::string tkey = to_lower_ascii(*tname);
        auto& ts = loaded[tkey];
        ts.table_name = tkey;
        ts.row_count = static_cast<uint64_t>(std::max<int64_t>(0, *rcount));
        ts.page_count = static_cast<uint64_t>(std::max<int64_t>(0, *pcount));
        if (const auto* ts_val = std::get_if<TimestampValue>(&row[9])) {
            ts.analyzed_at_micros = ts_val->micros_since_epoch;
        }

        if (*cname == "*") {
            continue;
        }
        auto user_tbl = catalog_->get_table(*tname);
        DataType col_type = DataType::VARCHAR;
        if (user_tbl != nullptr) {
            if (auto cidx = user_tbl->find_column(*cname); cidx.has_value()) {
                col_type = user_tbl->columns[*cidx].type;
            }
        }

        ColumnStats cs{};
        cs.column_name = to_lower_ascii(*cname);
        cs.null_count = static_cast<uint64_t>(std::max<int64_t>(0, *ncount));
        cs.ndv = static_cast<uint64_t>(std::max<int64_t>(0, *ndv));

        if (const auto* min_s = std::get_if<std::string>(&row[6])) {
            if (col_type == DataType::TIMESTAMP) {
                cs.min_val = parse_timestamp(*min_s).transform([](auto v) { return Value{v}; });
            } else if (col_type == DataType::DATE) {
                cs.min_val = parse_date(*min_s).transform([](auto v) { return Value{v}; });
            } else {
                cs.min_val = coerce_value(Value{*min_s}, col_type);
            }
            if (!cs.min_val.has_value()) cs.min_val = Value{*min_s};
        }
        if (const auto* max_s = std::get_if<std::string>(&row[7])) {
            if (col_type == DataType::TIMESTAMP) {
                cs.max_val = parse_timestamp(*max_s).transform([](auto v) { return Value{v}; });
            } else if (col_type == DataType::DATE) {
                cs.max_val = parse_date(*max_s).transform([](auto v) { return Value{v}; });
            } else {
                cs.max_val = coerce_value(Value{*max_s}, col_type);
            }
            if (!cs.max_val.has_value()) cs.max_val = Value{*max_s};
        }
        if (const auto* jv = std::get_if<JsonValue>(&row[8])) {
            cs.histogram_bounds = StatsCatalog::decode_histogram_json(jv->json, col_type);
        } else if (const auto* js = std::get_if<std::string>(&row[8])) {
            cs.histogram_bounds = StatsCatalog::decode_histogram_json(*js, col_type);
        }
        ts.columns[cs.column_name] = std::move(cs);
    }

    for (auto& [_, ts] : loaded) {
        stats_catalog_->put_table_stats(std::move(ts));
    }
    return {};
}

Result<QueryResult> QueryEngine::exec_analyze(const AnalyzeStmt& stmt,
                                              transaction::Transaction* txn)
{
    std::vector<std::string> targets;
    if (stmt.table_name.has_value()) {
        auto tbl = catalog_->get_table(*stmt.table_name);
        if (tbl == nullptr) {
            return make_error(ErrorCode::SemanticError,
                              "Table does not exist: " + *stmt.table_name);
        }
        targets.push_back(tbl->name);
    } else {
        for (const auto& tname : catalog_->list_tables()) {
            if (!auth::is_internal_table(tname)) {
                targets.push_back(tname);
            }
        }
    }

    // Ensure __tdb_stats system table exists.
    if (catalog_->get_table(auth::kStatsTableName) == nullptr) {
        CreateTableStmt ct{};
        ct.table_name = std::string(auth::kStatsTableName);
        ct.if_not_exists = true;
        ct.columns = {
            ColumnDef{"table_name", DataType::VARCHAR, false, false, "", std::nullopt},
            ColumnDef{"column_name", DataType::VARCHAR, false, false, "", std::nullopt},
            ColumnDef{"row_count", DataType::INT64, false, false, "", std::nullopt},
            ColumnDef{"page_count", DataType::INT64, false, false, "", std::nullopt},
            ColumnDef{"null_count", DataType::INT64, false, false, "", std::nullopt},
            ColumnDef{"ndv", DataType::INT64, false, false, "", std::nullopt},
            ColumnDef{"min_val", DataType::VARCHAR, true, false, "", std::nullopt},
            ColumnDef{"max_val", DataType::VARCHAR, true, false, "", std::nullopt},
            ColumnDef{"histogram_json", DataType::JSON, true, false, "", std::nullopt},
            ColumnDef{"analyzed_at", DataType::TIMESTAMP, false, false, "", std::nullopt},
        };
        ct.primary_key_columns = {"table_name", "column_name"};
        if (auto cr = exec_create_table(ct, txn); !cr) {
            return std::unexpected(cr.error());
        }
    }

    auto stats_tbl = catalog_->get_table(auth::kStatsTableName);
    if (stats_tbl == nullptr) {
        return make_error(ErrorCode::IOError, "Failed to access __tinydb_stats table");
    }

    constexpr std::size_t kMaxSample = 16384;
    const int64_t now_micros = std::chrono::duration_cast<std::chrono::microseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count();

    uint64_t analyzed_count = 0;
    ExecutionContext ctx = make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn);

    for (const auto& tname : targets) {
        auto table = catalog_->get_table(tname);
        if (table == nullptr) {
            continue;
        }

        // Count distinct heap pages in the table's page chain.
        uint64_t page_count = 0;
        PageID pid = catalog_->get_table_first_heap_page(table->name);
        std::unordered_set<PageID> seen_pages;
        while (pid != INVALID_PAGE_ID && seen_pages.insert(pid).second) {
            ++page_count;
            auto g = buffer_pool_->fetch_page_read(pid);
            if (!g) break;
            storage::ConstSlottedPage sp(g->data());
            pid = sp.next_page_id();
        }

        const std::size_t ncols = table->columns.size();
        std::vector<uint64_t> null_counts(ncols, 0);
        std::vector<std::vector<Value>> samples(ncols);
        std::vector<uint64_t> non_null_seen(ncols, 0);
        std::mt19937_64 rng(0x9E3779B97F4A7C15ULL);

        SeqScanExecutor scan(ctx, table);
        if (auto r = scan.init(); !r) {
            return std::unexpected(r.error());
        }

        uint64_t row_count = 0;
        while (true) {
            auto row = scan.next();
            if (!row) {
                return std::unexpected(row.error());
            }
            if (!row->has_value()) {
                break;
            }
            ++row_count;
            for (std::size_t c = 0; c < ncols; ++c) {
                if (c >= (*row)->size() || is_null((**row)[c])) {
                    ++null_counts[c];
                    continue;
                }
                const uint64_t idx_seen = non_null_seen[c]++;
                if (samples[c].size() < kMaxSample) {
                    samples[c].push_back((**row)[c]);
                } else {
                    std::uniform_int_distribution<uint64_t> dist(0, idx_seen);
                    const uint64_t j = dist(rng);
                    if (j < kMaxSample) {
                        samples[c][j] = (**row)[c];
                    }
                }
            }
        }

        TableStats ts{};
        ts.table_name = to_lower_ascii(table->name);
        ts.row_count = row_count;
        ts.page_count = page_count;
        ts.analyzed_at_micros = now_micros;

        // Delete existing stats rows for this table inside txn.
        {
            auto eq_expr = std::make_unique<Expr>();
            auto col_e = std::make_unique<Expr>();
            col_e->node = ColumnRefExpr{"", "table_name"};
            auto lit_e = std::make_unique<Expr>();
            lit_e->node = LiteralExpr{Value{ts.table_name}};
            eq_expr->node = BinaryExpr{BinaryOp::EQ, std::move(col_e), std::move(lit_e)};
            DeleteStmt del{};
            del.table_name = std::string(auth::kStatsTableName);
            del.where_clause = std::move(eq_expr);
            if (auto dr = exec_delete(del, txn, nullptr); !dr) {
                return std::unexpected(dr.error());
            }
        }

        auto insert_stat_row = [&](const std::string& col_name, uint64_t ncount, uint64_t ndv,
                                   const std::optional<Value>& min_v,
                                   const std::optional<Value>& max_v,
                                   const std::string& hist_json) -> Result<void> {
            InsertStmt ins{};
            ins.table_name = std::string(auth::kStatsTableName);
            std::vector<ExprPtr> row_exprs;
            auto make_lit = [](Value v) {
                auto e = std::make_unique<Expr>();
                e->node = LiteralExpr{std::move(v)};
                return e;
            };
            row_exprs.push_back(make_lit(Value{ts.table_name}));
            row_exprs.push_back(make_lit(Value{col_name}));
            row_exprs.push_back(make_lit(Value{static_cast<int64_t>(row_count)}));
            row_exprs.push_back(make_lit(Value{static_cast<int64_t>(page_count)}));
            row_exprs.push_back(make_lit(Value{static_cast<int64_t>(ncount)}));
            row_exprs.push_back(make_lit(Value{static_cast<int64_t>(ndv)}));
            row_exprs.push_back(
                make_lit(min_v.has_value() ? Value{value_to_string(*min_v)} : Value{std::monostate{}}));
            row_exprs.push_back(
                make_lit(max_v.has_value() ? Value{value_to_string(*max_v)} : Value{std::monostate{}}));
            row_exprs.push_back(make_lit(Value{JsonValue{hist_json}}));
            row_exprs.push_back(make_lit(Value{TimestampValue{now_micros}}));
            ins.rows.push_back(std::move(row_exprs));
            auto ir = exec_insert(ins, txn, nullptr);
            if (!ir) return std::unexpected(ir.error());
            return {};
        };

        if (ncols == 0) {
            if (auto ir = insert_stat_row("*", 0, 0, std::nullopt, std::nullopt, "[]"); !ir) {
                return std::unexpected(ir.error());
            }
        } else {
            for (std::size_t c = 0; c < ncols; ++c) {
                const ColumnDef& col = table->columns[c];
                const std::string clower = to_lower_ascii(col.name);
                ColumnStats cs{};
                cs.column_name = clower;
                cs.null_count = null_counts[c];

                auto& vals = samples[c];
                if (!vals.empty()) {
                    std::sort(vals.begin(), vals.end(),
                              [](const Value& a, const Value& b) {
                                  return compare_keys(a, b) < 0;
                              });
                    cs.min_val = vals.front();
                    cs.max_val = vals.back();

                    uint64_t sample_ndv = 1;
                    for (std::size_t i = 1; i < vals.size(); ++i) {
                        if (compare_keys(vals[i - 1], vals[i]) != 0) {
                            ++sample_ndv;
                        }
                    }
                    const uint64_t total_non_null = non_null_seen[c];
                    if (total_non_null > vals.size()) {
                        const double scaled = static_cast<double>(sample_ndv) *
                                              static_cast<double>(total_non_null) /
                                              static_cast<double>(vals.size());
                        cs.ndv = std::min<uint64_t>(total_non_null,
                                                    static_cast<uint64_t>(std::llround(scaled)));
                    } else {
                        cs.ndv = sample_ndv;
                    }

                    const bool orderable =
                        col.type == DataType::INT64 || col.type == DataType::DOUBLE ||
                        col.type == DataType::VARCHAR || col.type == DataType::TIMESTAMP ||
                        col.type == DataType::DATE;
                    if (orderable && cs.ndv > 0) {
                        const std::size_t bcount =
                            std::min<std::size_t>(MAX_HISTOGRAM_BUCKETS, static_cast<std::size_t>(sample_ndv));
                        cs.histogram_bounds.reserve(bcount);
                        for (std::size_t b = 1; b <= bcount; ++b) {
                            const std::size_t pos =
                                (b * (vals.size() - 1)) / bcount;
                            cs.histogram_bounds.push_back(vals[pos]);
                        }
                    }
                }

                const std::string hist_json =
                    StatsCatalog::encode_histogram_json(cs.histogram_bounds);
                if (auto ir = insert_stat_row(clower, cs.null_count, cs.ndv, cs.min_val,
                                              cs.max_val, hist_json);
                    !ir) {
                    return std::unexpected(ir.error());
                }
                ts.columns[clower] = std::move(cs);
            }
        }

        if (stats_catalog_ != nullptr) {
            stats_catalog_->put_table_stats(std::move(ts));
        }
        ++analyzed_count;
    }

    QueryResult res{};
    res.affected_rows = analyzed_count;
    res.message = "ANALYZE complete (" + std::to_string(analyzed_count) + " table(s))";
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

Result<void> QueryEngine::bulk_load_rows(std::string_view table_name,
                                         const std::vector<Tuple>& rows)
{
    auto table = catalog_->get_table(table_name);
    if (table == nullptr) {
        return make_error(ErrorCode::SemanticError, "Table does not exist: " + std::string(table_name));
    }
    if (rows.empty()) {
        return {};
    }

    auto txn_res = txn_manager_->begin();
    if (!txn_res) {
        return std::unexpected(txn_res.error());
    }
    transaction::Transaction* txn = *txn_res;
    ExecutionContext ctx =
        make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn, nullptr, nullptr,
                      work_mem_bytes_, temp_dir_);

    // Open all indexes once for the bulk load.
    std::vector<std::unique_ptr<index::BPlusTree>> trees;
    trees.reserve(table->indexes.size());
    for (std::size_t idx_pos = 0; idx_pos < table->indexes.size(); ++idx_pos) {
        const auto& idx = table->indexes[idx_pos];
        auto on_root = [cat = catalog_, tbl = table, idx_pos, txn](PageID new_root) {
            return cat->update_index_root(*tbl, idx_pos, new_root, txn);
        };
        trees.push_back(std::make_unique<index::BPlusTree>(
            buffer_pool_, idx.root_page_id, idx.key_type, idx.is_unique, txn_manager_, on_root, 0,
            idx.tree_latch));
    }

    transaction::MvccHeader hdr{};
    hdr.xmin = txn->txn_id;
    hdr.xmax = INVALID_TXN_ID;
    hdr.flags = 0;

    for (const auto& row : rows) {
        auto payload = serialize_tuple(row);
        if (!payload) {
            (void)txn_manager_->abort(*txn);
            return std::unexpected(payload.error());
        }
        auto encoded = encode_mvcc_tuple(ctx, hdr, *payload);
        if (!encoded) {
            (void)txn_manager_->abort(*txn);
            return std::unexpected(encoded.error());
        }
        auto rid = heap_insert_tuple(ctx, table.get(), *encoded);
        if (!rid) {
            (void)txn_manager_->abort(*txn);
            return std::unexpected(rid.error());
        }
        for (std::size_t idx_pos = 0; idx_pos < table->indexes.size(); ++idx_pos) {
            const auto& idx = table->indexes[idx_pos];
            if (idx.is_fulltext) {
                if (idx.column_index < row.size() && !is_null(row[idx.column_index])) {
                    if (auto ir = index::FtsIndex::index_document(
                            *trees[idx_pos], value_to_string(row[idx.column_index]), *rid, txn);
                        !ir) {
                        (void)txn_manager_->abort(*txn);
                        return std::unexpected(ir.error());
                    }
                }
                continue;
            }
            auto key = extract_index_key(idx, row);
            if (!key.has_value()) {
                continue;
            }
            if (auto ir = trees[idx_pos]->insert(*key, *rid, txn); !ir) {
                (void)txn_manager_->abort(*txn);
                return std::unexpected(ir.error());
            }
        }
    }

    if (auto cr = txn_manager_->commit(*txn); !cr) {
        return std::unexpected(cr.error());
    }
    return {};
}

std::optional<CompiledSelectPlan> QueryEngine::try_compile_select_plan(
    const Statement& stmt, uint64_t catalog_epoch) const
{
    const auto* sel = std::get_if<SelectStmt>(&stmt);
    if (sel == nullptr) {
        return std::nullopt;
    }
    if (!sel->ctes.empty() || !sel->set_ops.empty() || sel->distinct || sel->table_name.empty() ||
        sel->from_table.has_value() || !sel->joins.empty() || !sel->group_by.empty() ||
        sel->having_clause != nullptr || !sel->order_by.empty() || sel->offset.has_value() ||
        sel->where_clause == nullptr) {
        return std::nullopt;
    }
    auto table = catalog_->get_table(sel->table_name);
    if (table == nullptr) {
        return std::nullopt;
    }

    // Match simple WHERE col = $param
    const auto* bin = std::get_if<BinaryExpr>(&sel->where_clause->node);
    if (bin == nullptr || bin->op != BinaryOp::EQ || bin->left == nullptr || bin->right == nullptr) {
        return std::nullopt;
    }
    const ColumnRefExpr* col_ref = std::get_if<ColumnRefExpr>(&bin->left->node);
    const ParamExpr* param_expr = std::get_if<ParamExpr>(&bin->right->node);
    if (col_ref == nullptr || param_expr == nullptr) {
        col_ref = std::get_if<ColumnRefExpr>(&bin->right->node);
        param_expr = std::get_if<ParamExpr>(&bin->left->node);
    }
    if (col_ref == nullptr || param_expr == nullptr) {
        return std::nullopt;
    }
    auto col_idx_res = table->resolve_column(col_ref->table_name, col_ref->column_name);
    if (!col_idx_res) {
        return std::nullopt;
    }
    std::optional<std::size_t> matched_idx_pos;
    for (std::size_t i = 0; i < table->indexes.size(); ++i) {
        const auto& idx = table->indexes[i];
        if (!idx.is_composite() && idx.is_unique && idx.column_index == *col_idx_res) {
            matched_idx_pos = i;
            break;
        }
    }
    if (!matched_idx_pos.has_value()) {
        return std::nullopt;
    }

    // Match simple projection list (* or column refs only).
    CompiledSelectPlan plan{};
    plan.catalog_epoch = catalog_epoch;
    plan.table = table;
    plan.index_pos = *matched_idx_pos;
    plan.is_simple_pk_or_index_point_lookup = true;
    plan.lookup_param_index = static_cast<int32_t>(param_expr->index);

    for (const auto& item : sel->select_list) {
        if (item.is_star) {
            if (!item.star_table.empty() &&
                to_lower_ascii(item.star_table) != to_lower_ascii(table->name)) {
                return std::nullopt;
            }
            for (std::size_t i = 0; i < table->columns.size(); ++i) {
                plan.projected_col_indices.push_back(i);
                plan.output_columns.push_back(table->columns[i].name);
            }
        } else if (item.expr != nullptr) {
            const auto* cr = std::get_if<ColumnRefExpr>(&item.expr->node);
            if (cr == nullptr) {
                return std::nullopt;
            }
            auto pi = table->resolve_column(cr->table_name, cr->column_name);
            if (!pi) {
                return std::nullopt;
            }
            plan.projected_col_indices.push_back(*pi);
            plan.output_columns.push_back(item.alias.has_value() ? *item.alias
                                                                 : table->columns[*pi].name);
        } else {
            return std::nullopt;
        }
    }
    return plan;
}

Result<QueryResult> QueryEngine::exec_fast_point_lookup(
    const CompiledSelectPlan& plan, const Value& bound_key, transaction::Transaction* txn) const
{
    QueryResult res{};
    res.columns = plan.output_columns;
    res.used_index = true;

    if (plan.table == nullptr || plan.index_pos >= plan.table->indexes.size()) {
        return make_error(ErrorCode::TxAborted, "Compiled plan invalidated by schema change");
    }
    if (is_null(bound_key)) {
        return res;
    }

    const auto& idx = plan.table->indexes[plan.index_pos];
    auto coerced = coerce_value(bound_key, idx.key_type);
    if (!coerced.has_value()) {
        return make_error(ErrorCode::SemanticError,
                          "Cannot coerce lookup parameter to index key type");
    }

    ExecutionContext ctx =
        make_exec_ctx(buffer_pool_, catalog_, txn_manager_, txn, nullptr, nullptr,
                      work_mem_bytes_, temp_dir_);
    if (txn_manager_ != nullptr && txn != nullptr) {
        const uint64_t oid = table_oid(plan.table.get());
        if (auto lk = txn_manager_->lock_manager().lock(
                txn->txn_id, transaction::LockResource::table(oid), transaction::LockMode::IS);
            !lk) {
            return std::unexpected(lk.error());
        }
        if (txn->isolation_level == transaction::IsolationLevel::SERIALIZABLE) {
            txn_manager_->mvcc_manager().record_siread_table(txn->txn_id, oid);
        }
    }

    const PageID root_pid = catalog_->get_index_root_page(plan.table->name, plan.index_pos);
    index::BPlusTree tree(buffer_pool_, root_pid, idx.key_type, idx.is_unique, txn_manager_,
                          index::BPlusTree::RootChangeCallback{}, 0, idx.tree_latch);
    auto found = tree.find(*coerced);
    if (!found) {
        return std::unexpected(found.error());
    }
    if (!found->has_value()) {
        return res;
    }

    auto resolved = resolve_forwarded_rid(ctx, **found);
    if (!resolved) {
        return std::unexpected(resolved.error());
    }
    if (!resolved->has_value()) {
        return res;
    }

    const RID head_rid = **resolved;
    RID cur_rid = head_rid;
    std::array<RID, 16> small_visited{};
    std::size_t visited_count = 0;
    while (cur_rid.is_valid()) {
        bool seen = false;
        for (std::size_t i = 0; i < visited_count; ++i) {
            if (small_visited[i] == cur_rid) {
                seen = true;
                break;
            }
        }
        if (seen) break;
        if (visited_count < small_visited.size()) {
            small_visited[visited_count++] = cur_rid;
        }

        auto guard = buffer_pool_->fetch_page_read(cur_rid.page_id);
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
        if (txn_manager_ == nullptr ||
            txn_manager_->mvcc_manager().is_visible(hdr, ctx.snapshot)) {
            if (txn_manager_ != nullptr && txn != nullptr &&
                txn->isolation_level == transaction::IsolationLevel::SERIALIZABLE) {
                txn_manager_->mvcc_manager().record_siread_tuple(txn->txn_id, head_rid);
            }
            Tuple full_row;
            if (auto dec = decode_mvcc_tuple_into(ctx, *raw, full_row); !dec) {
                return std::unexpected(dec.error());
            }
            pad_tuple_to_schema(full_row, *plan.table);
            Tuple projected;
            projected.reserve(plan.projected_col_indices.size());
            for (std::size_t ci : plan.projected_col_indices) {
                projected.push_back(ci < full_row.size() ? full_row[ci] : Value{std::monostate{}});
            }
            res.rows.push_back(std::move(projected));
            res.affected_rows = 1;
            return res;
        }
        if (txn_manager_ != nullptr && txn != nullptr &&
            txn->isolation_level == transaction::IsolationLevel::SERIALIZABLE) {
            if (hdr.xmin != 0 && hdr.xmin != txn->txn_id) {
                txn_manager_->mvcc_manager().on_read_newer_version(txn->txn_id, hdr.xmin);
            }
            if (hdr.xmax != INVALID_TXN_ID && hdr.xmax != txn->txn_id) {
                txn_manager_->mvcc_manager().on_read_newer_version(txn->txn_id, hdr.xmax);
            }
        }
        cur_rid = hdr.prev_version_rid;
    }
    return res;
}

} // namespace tdb::query
