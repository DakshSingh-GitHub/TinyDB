#include "tinydb/query/catalog.hpp"

#include "tinydb/common/auth.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <unordered_set>

#include "tinydb/common/serializer.hpp"
#include "tinydb/storage/slotted_page.hpp"

namespace tinydb::query {

std::string to_lower_ascii(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::optional<std::size_t> TableInfo::find_column(std::string_view col_name) const noexcept
{
    const std::string target = to_lower_ascii(col_name);
    for (std::size_t i = 0; i < columns.size(); ++i) {
        if (to_lower_ascii(columns[i].name) == target) {
            return i;
        }
    }
    return std::nullopt;
}

Result<std::size_t> TableInfo::resolve_column(std::string_view tbl_name,
                                              std::string_view col_name) const
{
    const std::string target_col = to_lower_ascii(col_name);
    if (!tbl_name.empty()) {
        const std::string target_tbl = to_lower_ascii(tbl_name);
        std::optional<std::size_t> matched;
        for (std::size_t i = 0; i < columns.size(); ++i) {
            const std::string qual =
                columns[i].table_qualifier.empty() ? to_lower_ascii(name)
                                                   : to_lower_ascii(columns[i].table_qualifier);
            if (qual == target_tbl && to_lower_ascii(columns[i].name) == target_col) {
                if (matched.has_value()) {
                    return make_error(ErrorCode::SemanticError,
                                      "Ambiguous column '" + std::string(tbl_name) + "." +
                                          std::string(col_name) + "'");
                }
                matched = i;
            }
        }
        if (matched.has_value()) {
            return *matched;
        }
        return make_error(ErrorCode::SemanticError,
                          "Unknown column '" + std::string(tbl_name) + "." +
                              std::string(col_name) + "'");
    }

    std::optional<std::size_t> matched;
    for (std::size_t i = 0; i < columns.size(); ++i) {
        if (to_lower_ascii(columns[i].name) == target_col) {
            if (matched.has_value()) {
                return make_error(ErrorCode::SemanticError,
                                  "Ambiguous column reference '" + std::string(col_name) + "'");
            }
            matched = i;
        }
    }
    if (matched.has_value()) {
        return *matched;
    }
    return make_error(ErrorCode::SemanticError,
                      "Unknown column '" + std::string(col_name) + "' in table '" + name + "'");
}

const IndexInfo* TableInfo::find_index_for_column(std::size_t col_idx) const noexcept
{
    for (const auto& idx : indexes) {
        if (idx.column_index == col_idx) {
            return &idx;
        }
    }
    return nullptr;
}

IndexInfo* TableInfo::find_index_by_name(std::string_view idx_name) noexcept
{
    const std::string target = to_lower_ascii(idx_name);
    for (auto& idx : indexes) {
        if (to_lower_ascii(idx.name) == target) {
            return &idx;
        }
    }
    return nullptr;
}

Catalog::Catalog(storage::BufferPool* buffer_pool, transaction::TransactionManager* txn_manager)
    : buffer_pool_(buffer_pool), txn_manager_(txn_manager)
{}

Result<std::vector<std::byte>> Catalog::serialize_catalog() const
{
    const auto free_pages = buffer_pool_->snapshot_reusable_pages();
    // Estimate upper bound conservatively (including v3 metadata tail).
    std::size_t estimated = 4 + 4 + free_pages.size() * 4 + 16;
    for (const auto& [key, tp] : tables_) {
        (void)key;
        const TableInfo& t = *tp;
        estimated += 4 + t.name.size() + 4 + 4 + 4;
        estimated += 16; // v3 table header
        for (const auto& c : t.columns) {
            estimated += 4 + c.name.size() + 3 + 1;
            if (c.default_value.has_value()) {
                estimated += serialized_value_size(*c.default_value);
            }
        }
        estimated += 4;
        for (const auto& idx : t.indexes) {
            estimated += 4 + idx.name.size() + 4 + idx.table_name.size() + 4 +
                         idx.column_name.size() + 4 + 1 + 4 + 1;
            estimated += 4 + idx.column_indices.size() * 4 + 4;
            for (const auto& cn : idx.column_names) {
                estimated += 4 + cn.size();
            }
        }
        for (const auto& chk : t.check_constraints) {
            estimated += 4 + chk.size();
        }
        for (const auto& fk : t.foreign_keys) {
            estimated += 16 + fk.ref_table.size();
            for (const auto& fc : fk.columns) estimated += 4 + fc.size();
            for (const auto& rc : fk.ref_columns) estimated += 4 + rc.size();
        }
    }

    std::vector<std::byte> buf(estimated);
    BinaryWriter w(buf);

    if (auto r = w.write_u32(static_cast<uint32_t>(tables_.size())); !r) {
        return std::unexpected(r.error());
    }
    for (const auto& [key, tp] : tables_) {
        (void)key;
        const TableInfo& t = *tp;
        if (auto r = w.write_string(t.name); !r) return std::unexpected(r.error());
        if (auto r = w.write_u32(t.first_heap_page_id); !r) return std::unexpected(r.error());
        if (auto r = w.write_u32(t.last_heap_page_id); !r) return std::unexpected(r.error());
        if (auto r = w.write_u32(static_cast<uint32_t>(t.columns.size())); !r) {
            return std::unexpected(r.error());
        }
        for (const auto& c : t.columns) {
            if (auto r = w.write_string(c.name); !r) return std::unexpected(r.error());
            if (auto r = w.write_u8(static_cast<uint8_t>(c.type)); !r) {
                return std::unexpected(r.error());
            }
            if (auto r = w.write_bool(c.nullable); !r) return std::unexpected(r.error());
            if (auto r = w.write_bool(c.primary_key); !r) return std::unexpected(r.error());
        }
        if (auto r = w.write_u32(static_cast<uint32_t>(t.indexes.size())); !r) {
            return std::unexpected(r.error());
        }
        for (const auto& idx : t.indexes) {
            if (auto r = w.write_string(idx.name); !r) return std::unexpected(r.error());
            if (auto r = w.write_string(idx.table_name); !r) return std::unexpected(r.error());
            if (auto r = w.write_string(idx.column_name); !r) return std::unexpected(r.error());
            if (auto r = w.write_u32(idx.column_index); !r) return std::unexpected(r.error());
            if (auto r = w.write_u8(static_cast<uint8_t>(idx.key_type)); !r) {
                return std::unexpected(r.error());
            }
            if (auto r = w.write_u32(idx.root_page_id); !r) return std::unexpected(r.error());
            if (auto r = w.write_bool(idx.is_unique); !r) return std::unexpected(r.error());
        }
    }

    // Format v2 tail: persisted reusable free-page list.
    if (auto r = w.write_u32(static_cast<uint32_t>(free_pages.size())); !r) {
        return std::unexpected(r.error());
    }
    for (PageID pid : free_pages) {
        if (auto r = w.write_u32(pid); !r) return std::unexpected(r.error());
    }

    // Format v3 tail: extended schema metadata (defaults, CHECKs, FKs, composite indexes).
    static constexpr uint32_t kCatalogV3Magic = 0x54444233U; // "TDB3"
    if (auto r = w.write_u32(kCatalogV3Magic); !r) return std::unexpected(r.error());
    for (const auto& [key, tp] : tables_) {
        (void)key;
        const TableInfo& t = *tp;
        for (const auto& c : t.columns) {
            if (auto r = w.write_bool(c.default_value.has_value()); !r) {
                return std::unexpected(r.error());
            }
            if (c.default_value.has_value()) {
                if (auto r = w.write_value(*c.default_value); !r) {
                    return std::unexpected(r.error());
                }
            }
        }
        if (auto r = w.write_u32(static_cast<uint32_t>(t.check_constraints.size())); !r) {
            return std::unexpected(r.error());
        }
        for (const auto& chk : t.check_constraints) {
            if (auto r = w.write_string(chk); !r) return std::unexpected(r.error());
        }
        if (auto r = w.write_u32(static_cast<uint32_t>(t.foreign_keys.size())); !r) {
            return std::unexpected(r.error());
        }
        for (const auto& fk : t.foreign_keys) {
            if (auto r = w.write_u32(static_cast<uint32_t>(fk.columns.size())); !r) {
                return std::unexpected(r.error());
            }
            for (const auto& fc : fk.columns) {
                if (auto r = w.write_string(fc); !r) return std::unexpected(r.error());
            }
            if (auto r = w.write_string(fk.ref_table); !r) return std::unexpected(r.error());
            if (auto r = w.write_u32(static_cast<uint32_t>(fk.ref_columns.size())); !r) {
                return std::unexpected(r.error());
            }
            for (const auto& rc : fk.ref_columns) {
                if (auto r = w.write_string(rc); !r) return std::unexpected(r.error());
            }
            if (auto r = w.write_bool(fk.on_delete_cascade); !r) {
                return std::unexpected(r.error());
            }
        }
        for (const auto& idx : t.indexes) {
            if (auto r = w.write_u32(static_cast<uint32_t>(idx.column_indices.size())); !r) {
                return std::unexpected(r.error());
            }
            for (uint32_t ci : idx.column_indices) {
                if (auto r = w.write_u32(ci); !r) return std::unexpected(r.error());
            }
            if (auto r = w.write_u32(static_cast<uint32_t>(idx.column_names.size())); !r) {
                return std::unexpected(r.error());
            }
            for (const auto& cn : idx.column_names) {
                if (auto r = w.write_string(cn); !r) return std::unexpected(r.error());
            }
        }
    }

    buf.resize(w.position());
    return buf;
}

Result<void> Catalog::deserialize_catalog(std::span<const std::byte> data)
{
    BinaryReader r(data);
    auto table_cnt = r.read_u32();
    if (!table_cnt) {
        return std::unexpected(table_cnt.error());
    }

    std::map<std::string, std::shared_ptr<TableInfo>> loaded;
    for (uint32_t t = 0; t < *table_cnt; ++t) {
        auto info = std::make_shared<TableInfo>();
        auto name = r.read_string();
        auto first_pid = r.read_u32();
        auto last_pid = r.read_u32();
        auto col_cnt = r.read_u32();
        if (!name || !first_pid || !last_pid || !col_cnt) {
            return make_error(ErrorCode::CorruptPage, "Corrupt table entry in catalog");
        }
        info->name = std::move(*name);
        info->first_heap_page_id = *first_pid;
        info->last_heap_page_id = *last_pid;
        info->columns.reserve(*col_cnt);

        for (uint32_t c = 0; c < *col_cnt; ++c) {
            auto cname = r.read_string();
            auto ctype = r.read_u8();
            auto nullable = r.read_bool();
            auto pk = r.read_bool();
            if (!cname || !ctype || !nullable || !pk) {
                return make_error(ErrorCode::CorruptPage, "Corrupt column entry in catalog");
            }
            ColumnDef cd{};
            cd.name = std::move(*cname);
            cd.type = static_cast<DataType>(*ctype);
            cd.nullable = *nullable;
            cd.primary_key = *pk;
            info->columns.push_back(std::move(cd));
        }

        auto idx_cnt = r.read_u32();
        if (!idx_cnt) {
            return make_error(ErrorCode::CorruptPage, "Corrupt index count in catalog");
        }
        info->indexes.reserve(*idx_cnt);
        for (uint32_t i = 0; i < *idx_cnt; ++i) {
            auto iname = r.read_string();
            auto tname = r.read_string();
            auto cname = r.read_string();
            auto col_idx = r.read_u32();
            auto ktype = r.read_u8();
            auto root_pid = r.read_u32();
            auto uniq = r.read_bool();
            if (!iname || !tname || !cname || !col_idx || !ktype || !root_pid || !uniq) {
                return make_error(ErrorCode::CorruptPage, "Corrupt index entry in catalog");
            }
            info->indexes.push_back(IndexInfo{
                std::move(*iname),
                std::move(*tname),
                std::move(*cname),
                *col_idx,
                static_cast<DataType>(*ktype),
                *root_pid,
                *uniq,
            });
        }

        const std::string key = to_lower_ascii(info->name);
        loaded.emplace(key, std::move(info));
    }

    tables_ = std::move(loaded);

    // Optional v2 free-page list tail (absent in legacy v1 catalog payloads).
    std::vector<PageID> free_pages;
    if (r.remaining() >= 4) {
        auto fp_cnt = r.read_u32();
        if (fp_cnt && *fp_cnt <= r.remaining() / 4) {
            free_pages.reserve(*fp_cnt);
            for (uint32_t i = 0; i < *fp_cnt; ++i) {
                auto pid = r.read_u32();
                if (!pid) {
                    return make_error(ErrorCode::CorruptPage, "Corrupt free-page list in catalog");
                }
                free_pages.push_back(*pid);
            }
        }
    }
    buffer_pool_->set_reusable_pages(std::move(free_pages));

    // Optional v3 extended metadata tail ("TDB3").
    static constexpr uint32_t kCatalogV3Magic = 0x54444233U;
    if (r.remaining() >= 4) {
        auto magic = r.read_u32();
        if (magic && *magic == kCatalogV3Magic) {
            for (auto& [key, tp] : tables_) {
                (void)key;
                TableInfo& t = *tp;
                for (auto& c : t.columns) {
                    auto has_def = r.read_bool();
                    if (!has_def) {
                        return make_error(ErrorCode::CorruptPage,
                                          "Corrupt v3 default flag in catalog");
                    }
                    if (*has_def) {
                        auto dv = r.read_value();
                        if (!dv) return std::unexpected(dv.error());
                        c.default_value = std::move(*dv);
                    }
                }
                auto chk_cnt = r.read_u32();
                if (!chk_cnt) return std::unexpected(chk_cnt.error());
                t.check_constraints.reserve(*chk_cnt);
                for (uint32_t i = 0; i < *chk_cnt; ++i) {
                    auto s = r.read_string();
                    if (!s) return std::unexpected(s.error());
                    t.check_constraints.push_back(std::move(*s));
                }
                auto fk_cnt = r.read_u32();
                if (!fk_cnt) return std::unexpected(fk_cnt.error());
                t.foreign_keys.reserve(*fk_cnt);
                for (uint32_t i = 0; i < *fk_cnt; ++i) {
                    ForeignKeyDef fk{};
                    auto fc_cnt = r.read_u32();
                    if (!fc_cnt) return std::unexpected(fc_cnt.error());
                    for (uint32_t j = 0; j < *fc_cnt; ++j) {
                        auto fc = r.read_string();
                        if (!fc) return std::unexpected(fc.error());
                        fk.columns.push_back(std::move(*fc));
                    }
                    auto rt = r.read_string();
                    if (!rt) return std::unexpected(rt.error());
                    fk.ref_table = std::move(*rt);
                    auto rc_cnt = r.read_u32();
                    if (!rc_cnt) return std::unexpected(rc_cnt.error());
                    for (uint32_t j = 0; j < *rc_cnt; ++j) {
                        auto rc = r.read_string();
                        if (!rc) return std::unexpected(rc.error());
                        fk.ref_columns.push_back(std::move(*rc));
                    }
                    auto casc = r.read_bool();
                    if (!casc) return std::unexpected(casc.error());
                    fk.on_delete_cascade = *casc;
                    t.foreign_keys.push_back(std::move(fk));
                }
                for (auto& idx : t.indexes) {
                    auto ci_cnt = r.read_u32();
                    if (!ci_cnt) return std::unexpected(ci_cnt.error());
                    idx.column_indices.reserve(*ci_cnt);
                    for (uint32_t j = 0; j < *ci_cnt; ++j) {
                        auto ci = r.read_u32();
                        if (!ci) return std::unexpected(ci.error());
                        idx.column_indices.push_back(*ci);
                    }
                    auto cn_cnt = r.read_u32();
                    if (!cn_cnt) return std::unexpected(cn_cnt.error());
                    idx.column_names.reserve(*cn_cnt);
                    for (uint32_t j = 0; j < *cn_cnt; ++j) {
                        auto cn = r.read_string();
                        if (!cn) return std::unexpected(cn.error());
                        idx.column_names.push_back(std::move(*cn));
                    }
                }
            }
        }
    }
    return {};
}

Result<void> Catalog::load()
{
    std::lock_guard lock(mutex_);
    if (buffer_pool_->disk_manager()->num_pages() == 0) {
        PageID pid = INVALID_PAGE_ID;
        {
            auto guard = buffer_pool_->new_page(pid);
            if (!guard) {
                return std::unexpected(guard.error());
            }
            if (pid != CATALOG_PAGE_ID) {
                return make_error(ErrorCode::CorruptPage,
                                  "Initial catalog page must have PageID 0");
            }
        }
        tables_.clear();
        if (auto res = save(nullptr); !res) {
            return res;
        }
        return buffer_pool_->flush_page(CATALOG_PAGE_ID);
    }
    return reload();
}

Result<void> Catalog::reload()
{
    std::lock_guard lock(mutex_);
    auto g0 = buffer_pool_->fetch_page_read(CATALOG_PAGE_ID);
    if (!g0) {
        return std::unexpected(g0.error());
    }

    BinaryReader r(g0->data());
    auto lsn = r.read_u64();
    auto magic = r.read_u32();
    auto version = r.read_u16();
    auto flags = r.read_u16();
    auto next_pid = r.read_u32();
    auto total_len = r.read_u32();
    (void)lsn;
    (void)flags;

    if (!magic || !version || !next_pid || !total_len) {
        return make_error(ErrorCode::CorruptPage, "Failed reading catalog header");
    }
    if (*magic != DB_MAGIC) {
        return make_error(ErrorCode::CorruptPage, "Invalid TinyDB file header magic");
    }
    if (*version != DB_FORMAT_VERSION_V1 && *version != DB_FORMAT_VERSION) {
        return make_error(ErrorCode::CorruptPage, "Unsupported TinyDB file format version");
    }

    constexpr uint32_t kMaxCatalogBytes = 64U * 1024U * 1024U;
    if (*total_len > kMaxCatalogBytes) {
        return make_error(ErrorCode::CorruptPage,
                          "Catalog payload size exceeds safety limit");
    }
    if (auto* dm = buffer_pool_->disk_manager(); dm != nullptr) {
        const uint64_t max_file_bytes =
            static_cast<uint64_t>(std::max<PageID>(dm->num_pages(), 1)) * PAGE_SIZE;
        if (*total_len > max_file_bytes) {
            return make_error(ErrorCode::CorruptPage,
                              "Catalog payload size exceeds database file size");
        }
    }

    std::vector<std::byte> payload;
    payload.reserve(*total_len);

    const std::size_t first_chunk =
        std::min<std::size_t>(*total_len, PAGE_SIZE - PAGE0_HEADER_SIZE);
    payload.insert(payload.end(), g0->data().begin() + PAGE0_HEADER_SIZE,
                   g0->data().begin() + PAGE0_HEADER_SIZE + static_cast<std::ptrdiff_t>(first_chunk));
    g0->drop();

    PageID cur_overflow = *next_pid;
    std::unordered_set<PageID> visited_overflow;
    visited_overflow.insert(CATALOG_PAGE_ID);
    while (payload.size() < *total_len) {
        if (cur_overflow == INVALID_PAGE_ID) {
            return make_error(ErrorCode::CorruptPage,
                              "Truncated catalog overflow page chain");
        }
        if (!visited_overflow.insert(cur_overflow).second) {
            return make_error(ErrorCode::CorruptPage,
                              "Cycle detected in catalog overflow page chain");
        }
        auto og = buffer_pool_->fetch_page_read(cur_overflow);
        if (!og) {
            return std::unexpected(og.error());
        }
        BinaryReader ordr(og->data());
        (void)ordr.read_u64(); // LSN
        auto ov_next = ordr.read_u32();
        if (!ov_next) {
            return make_error(ErrorCode::CorruptPage, "Corrupt catalog overflow header");
        }
        const std::size_t remaining = *total_len - payload.size();
        const std::size_t chunk = std::min<std::size_t>(remaining, PAGE_SIZE - OVERFLOW_HEADER_SIZE);
        payload.insert(payload.end(), og->data().begin() + OVERFLOW_HEADER_SIZE,
                       og->data().begin() + OVERFLOW_HEADER_SIZE +
                           static_cast<std::ptrdiff_t>(chunk));
        cur_overflow = *ov_next;
    }

    return deserialize_catalog(payload);
}

Result<void> Catalog::save(transaction::Transaction* txn)
{
    std::lock_guard lock(mutex_);
    if (txn != nullptr) {
        txn->touched_catalog = true;
    }
    auto payload_res = serialize_catalog();
    if (!payload_res) {
        return std::unexpected(payload_res.error());
    }
    const auto& payload = *payload_res;

    // Collect existing overflow chain so we reuse overflow pages without leaking them.
    std::vector<PageID> existing_overflow;
    {
        auto g0 = buffer_pool_->fetch_page_read(CATALOG_PAGE_ID);
        if (g0) {
            BinaryReader r(g0->data());
            (void)r.read_u64();
            auto magic = r.read_u32();
            (void)r.read_u16();
            (void)r.read_u16();
            auto next_pid = r.read_u32();
            if (magic && *magic == DB_MAGIC && next_pid && *next_pid != INVALID_PAGE_ID) {
                PageID cur = *next_pid;
                g0->drop();
                while (cur != INVALID_PAGE_ID) {
                    existing_overflow.push_back(cur);
                    auto og = buffer_pool_->fetch_page_read(cur);
                    if (!og) {
                        break;
                    }
                    BinaryReader ordr(og->data());
                    (void)ordr.read_u64();
                    auto nxt = ordr.read_u32();
                    if (!nxt) {
                        break;
                    }
                    cur = *nxt;
                }
            }
        }
    }

    const std::size_t p0_cap = PAGE_SIZE - PAGE0_HEADER_SIZE;
    const std::size_t ov_cap = PAGE_SIZE - OVERFLOW_HEADER_SIZE;
    std::size_t overflow_needed = 0;
    if (payload.size() > p0_cap) {
        const std::size_t extra = payload.size() - p0_cap;
        overflow_needed = (extra + ov_cap - 1) / ov_cap;
    }

    while (existing_overflow.size() < overflow_needed) {
        PageID new_pid = INVALID_PAGE_ID;
        auto ng = buffer_pool_->new_page(new_pid);
        if (!ng) {
            return std::unexpected(ng.error());
        }
        existing_overflow.push_back(new_pid);
    }

    // Write Page 0
    {
        auto g0 = buffer_pool_->fetch_page_write(CATALOG_PAGE_ID);
        if (!g0) {
            return std::unexpected(g0.error());
        }
        std::array<std::byte, PAGE_SIZE> before{};
        if (txn != nullptr && txn_manager_ != nullptr) {
            std::memcpy(before.data(), g0->const_data().data(), PAGE_SIZE);
        }

        const LSN prev_lsn = storage::read_page_lsn(g0->const_data());
        std::memset(g0->data().data(), 0, PAGE_SIZE);

        BinaryWriter w(g0->data());
        const PageID first_ov =
            overflow_needed > 0 ? existing_overflow[0] : INVALID_PAGE_ID;
        if (auto r = w.write_u64(prev_lsn); !r) return r;
        if (auto r = w.write_u32(DB_MAGIC); !r) return r;
        if (auto r = w.write_u16(DB_FORMAT_VERSION); !r) return r;
        if (auto r = w.write_u16(0U); !r) return r;
        if (auto r = w.write_u32(first_ov); !r) return r;
        if (auto r = w.write_u32(static_cast<uint32_t>(payload.size())); !r) return r;

        const std::size_t chunk = std::min(payload.size(), p0_cap);
        if (chunk > 0) {
            std::memcpy(g0->data().data() + PAGE0_HEADER_SIZE, payload.data(), chunk);
        }

        if (txn != nullptr && txn_manager_ != nullptr) {
            auto lsn = txn_manager_->log_page_write(*txn, CATALOG_PAGE_ID, before,
                                                    g0->const_data());
            if (!lsn) {
                return std::unexpected(lsn.error());
            }
            storage::write_page_lsn(g0->data(), *lsn);
        }
    }

    // Write overflow pages if needed
    std::size_t offset = std::min(payload.size(), p0_cap);
    for (std::size_t i = 0; i < overflow_needed; ++i) {
        const PageID pid = existing_overflow[i];
        const PageID next_pid =
            (i + 1 < overflow_needed) ? existing_overflow[i + 1] : INVALID_PAGE_ID;

        auto og = buffer_pool_->fetch_page_write(pid);
        if (!og) {
            return std::unexpected(og.error());
        }
        std::array<std::byte, PAGE_SIZE> before{};
        if (txn != nullptr && txn_manager_ != nullptr) {
            std::memcpy(before.data(), og->const_data().data(), PAGE_SIZE);
        }

        const LSN prev_lsn = storage::read_page_lsn(og->const_data());
        std::memset(og->data().data(), 0, PAGE_SIZE);

        BinaryWriter w(og->data());
        if (auto r = w.write_u64(prev_lsn); !r) return r;
        if (auto r = w.write_u32(next_pid); !r) return r;

        const std::size_t chunk = std::min(payload.size() - offset, ov_cap);
        if (chunk > 0) {
            std::memcpy(og->data().data() + OVERFLOW_HEADER_SIZE, payload.data() + offset, chunk);
            offset += chunk;
        }

        if (txn != nullptr && txn_manager_ != nullptr) {
            auto lsn = txn_manager_->log_page_write(*txn, pid, before, og->const_data());
            if (!lsn) {
                return std::unexpected(lsn.error());
            }
            storage::write_page_lsn(og->data(), *lsn);
        }
    }

    return {};
}

Result<std::shared_ptr<TableInfo>> Catalog::create_table(TableInfo info,
                                                           transaction::Transaction* txn)
{
    std::lock_guard lock(mutex_);
    const std::string key = to_lower_ascii(info.name);
    if (tables_.contains(key)) {
        return make_error(ErrorCode::SemanticError,
                          "Table already exists: " + info.name);
    }
    auto ptr = std::make_shared<TableInfo>(std::move(info));
    auto [it, inserted] = tables_.emplace(key, ptr);
    (void)inserted;
    if (auto res = save(txn); !res) {
        tables_.erase(it);
        return std::unexpected(res.error());
    }
    return ptr;
}

Result<void> Catalog::drop_table(std::string_view table_name, transaction::Transaction* txn)
{
    std::lock_guard lock(mutex_);
    const std::string key = to_lower_ascii(table_name);
    auto it = tables_.find(key);
    if (it == tables_.end()) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + std::string(table_name));
    }
    auto backup = std::move(it->second);
    tables_.erase(it);
    if (auto res = save(txn); !res) {
        tables_.emplace(key, std::move(backup));
        return res;
    }
    return {};
}

Result<IndexInfo*> Catalog::add_index(std::string_view table_name, IndexInfo idx,
                                      transaction::Transaction* txn)
{
    std::lock_guard lock(mutex_);
    if (index_exists(idx.name)) {
        return make_error(ErrorCode::SemanticError, "Index already exists: " + idx.name);
    }
    auto table = get_table(table_name);
    if (table == nullptr) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + std::string(table_name));
    }
    table->indexes.push_back(std::move(idx));
    if (auto res = save(txn); !res) {
        table->indexes.pop_back();
        return std::unexpected(res.error());
    }
    return &table->indexes.back();
}

Result<std::pair<std::string, IndexInfo>> Catalog::drop_index(std::string_view index_name,
                                                              transaction::Transaction* txn)
{
    std::lock_guard lock(mutex_);
    const std::string target = to_lower_ascii(index_name);
    for (auto& [key, tp] : tables_) {
        (void)key;
        for (std::size_t i = 0; i < tp->indexes.size(); ++i) {
            if (to_lower_ascii(tp->indexes[i].name) == target) {
                IndexInfo removed = tp->indexes[i];
                std::string tname = tp->name;
                tp->indexes.erase(tp->indexes.begin() + static_cast<std::ptrdiff_t>(i));
                if (auto res = save(txn); !res) {
                    tp->indexes.insert(tp->indexes.begin() + static_cast<std::ptrdiff_t>(i),
                                       std::move(removed));
                    return std::unexpected(res.error());
                }
                return std::make_pair(std::move(tname), std::move(removed));
            }
        }
    }
    return make_error(ErrorCode::SemanticError, "Index does not exist: " + std::string(index_name));
}

Result<void> Catalog::rename_table(std::string_view old_name, std::string_view new_name,
                                   transaction::Transaction* txn)
{
    std::lock_guard lock(mutex_);
    const std::string old_key = to_lower_ascii(old_name);
    const std::string new_key = to_lower_ascii(new_name);
    auto it = tables_.find(old_key);
    if (it == tables_.end()) {
        return make_error(ErrorCode::SemanticError,
                          "Table does not exist: " + std::string(old_name));
    }
    if (old_key != new_key && tables_.contains(new_key)) {
        return make_error(ErrorCode::SemanticError,
                          "Table already exists: " + std::string(new_name));
    }
    auto ptr = it->second;
    const std::string prev_name = ptr->name;
    ptr->name = std::string(new_name);
    for (auto& idx : ptr->indexes) {
        idx.table_name = ptr->name;
    }
    if (old_key != new_key) {
        tables_.erase(it);
        tables_.emplace(new_key, ptr);
    }
    if (auto res = save(txn); !res) {
        ptr->name = prev_name;
        for (auto& idx : ptr->indexes) {
            idx.table_name = prev_name;
        }
        if (old_key != new_key) {
            tables_.erase(new_key);
            tables_.emplace(old_key, ptr);
        }
        return res;
    }
    return {};
}

Result<void> Catalog::update_table_heap_pages(TableInfo& table, PageID first_pid, PageID last_pid,
                                              transaction::Transaction* txn)
{
    std::lock_guard lock(mutex_);
    const PageID prev_first = table.first_heap_page_id;
    const PageID prev_last = table.last_heap_page_id;
    table.first_heap_page_id = first_pid;
    table.last_heap_page_id = last_pid;
    if (auto res = save(txn); !res) {
        table.first_heap_page_id = prev_first;
        table.last_heap_page_id = prev_last;
        return res;
    }
    return {};
}

Result<void> Catalog::update_index_root(TableInfo& table, std::size_t idx_pos, PageID new_root,
                                        transaction::Transaction* txn)
{
    std::lock_guard lock(mutex_);
    if (idx_pos >= table.indexes.size()) {
        return make_error(ErrorCode::InvalidArgument, "Index position out of range");
    }
    const PageID prev_root = table.indexes[idx_pos].root_page_id;
    table.indexes[idx_pos].root_page_id = new_root;
    if (auto res = save(txn); !res) {
        table.indexes[idx_pos].root_page_id = prev_root;
        return res;
    }
    return {};
}

PageID Catalog::get_table_first_heap_page(std::string_view table_name) const noexcept
{
    std::lock_guard lock(mutex_);
    auto it = tables_.find(to_lower_ascii(table_name));
    return it != tables_.end() ? it->second->first_heap_page_id : INVALID_PAGE_ID;
}

PageID Catalog::get_index_root_page(std::string_view table_name, std::size_t idx_pos) const noexcept
{
    std::lock_guard lock(mutex_);
    auto it = tables_.find(to_lower_ascii(table_name));
    if (it == tables_.end() || idx_pos >= it->second->indexes.size()) {
        return INVALID_PAGE_ID;
    }
    return it->second->indexes[idx_pos].root_page_id;
}

std::shared_ptr<TableInfo> Catalog::get_table(std::string_view table_name) noexcept
{
    std::lock_guard lock(mutex_);
    auto it = tables_.find(to_lower_ascii(table_name));
    return it != tables_.end() ? it->second : nullptr;
}

std::shared_ptr<const TableInfo> Catalog::get_table(std::string_view table_name) const noexcept
{
    std::lock_guard lock(mutex_);
    auto it = tables_.find(to_lower_ascii(table_name));
    return it != tables_.end() ? it->second : nullptr;
}

std::vector<std::string> Catalog::list_tables() const
{
    std::lock_guard lock(mutex_);
    std::vector<std::string> names;
    names.reserve(tables_.size());
    for (const auto& [k, info] : tables_) {
        (void)k;
        if (!auth::is_internal_table(info->name)) {
            names.push_back(info->name);
        }
    }
    return names;
}

std::size_t Catalog::table_count() const noexcept
{
    std::lock_guard lock(mutex_);
    std::size_t count = 0;
    for (const auto& [k, info] : tables_) {
        (void)k;
        if (!auth::is_internal_table(info->name)) {
            ++count;
        }
    }
    return count;
}

bool Catalog::index_exists(std::string_view index_name) const noexcept
{
    std::lock_guard lock(mutex_);
    const std::string target = to_lower_ascii(index_name);
    for (const auto& [k, table] : tables_) {
        (void)k;
        for (const auto& idx : table->indexes) {
            if (to_lower_ascii(idx.name) == target) {
                return true;
            }
        }
    }
    return false;
}

} // namespace tinydb::query
