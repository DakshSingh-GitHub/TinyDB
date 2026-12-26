#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

#include "tinydb/common/config.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/storage/buffer_pool.hpp"
#include "tinydb/transaction/transaction_manager.hpp"

namespace tinydb::query {

struct ColumnDef {
    std::string name;
    DataType type{DataType::INT64};
    bool nullable{true};
    bool primary_key{false};
    std::string table_qualifier; // transient: set for joined/aliased schemas
    std::optional<Value> default_value;
    bool auto_increment{false};
};

struct ForeignKeyDef {
    std::vector<std::string> columns;
    std::string ref_table;
    std::vector<std::string> ref_columns;
    bool on_delete_cascade{false};
};

struct IndexInfo {
    std::string name;
    std::string table_name;
    std::string column_name;
    uint32_t column_index{0};
    DataType key_type{DataType::INT64};
    PageID root_page_id{INVALID_PAGE_ID};
    bool is_unique{false};
    bool is_fulltext{false};
    std::shared_ptr<std::shared_mutex> tree_latch{std::make_shared<std::shared_mutex>()};
    std::vector<uint32_t> column_indices; // populated for composite indexes (size > 1)
    std::vector<std::string> column_names;

    [[nodiscard]] bool is_composite() const noexcept { return column_indices.size() > 1; }
};

struct TableInfo {
    std::string name;
    std::vector<ColumnDef> columns;
    PageID first_heap_page_id{INVALID_PAGE_ID};
    PageID last_heap_page_id{INVALID_PAGE_ID};
    std::vector<IndexInfo> indexes;
    std::shared_ptr<std::mutex> heap_mutex{std::make_shared<std::mutex>()};
    std::vector<std::string> check_constraints;
    std::vector<ForeignKeyDef> foreign_keys;
    int64_t next_auto_inc_id{1};

    [[nodiscard]] std::optional<std::size_t> find_column(std::string_view col_name) const noexcept;
    [[nodiscard]] Result<std::size_t> resolve_column(std::string_view tbl_name,
                                                     std::string_view col_name) const;
    [[nodiscard]] const IndexInfo* find_index_for_column(std::size_t col_idx) const noexcept;
    [[nodiscard]] IndexInfo* find_index_by_name(std::string_view idx_name) noexcept;
};

struct ViewInfo {
    std::string name;
    std::string select_sql;
};

enum class TriggerTiming : uint8_t {
    BEFORE = 0,
    AFTER = 1,
};

enum class TriggerEvent : uint8_t {
    INSERT = 0,
    UPDATE = 1,
    DELETE = 2,
};

struct TriggerInfo {
    std::string name;
    std::string table_name;
    TriggerTiming timing{TriggerTiming::BEFORE};
    TriggerEvent event{TriggerEvent::INSERT};
    std::string body_sql;
};

[[nodiscard]] std::string to_lower_ascii(std::string_view text);

class Catalog {
public:
    Catalog(storage::BufferPool* buffer_pool,
            transaction::TransactionManager* txn_manager = nullptr);

    [[nodiscard]] Result<void> load();
    [[nodiscard]] Result<void> reload();
    [[nodiscard]] Result<void> save(transaction::Transaction* txn = nullptr);

    [[nodiscard]] Result<std::shared_ptr<TableInfo>> create_table(
        TableInfo info, transaction::Transaction* txn = nullptr);
    [[nodiscard]] Result<void> drop_table(std::string_view table_name,
                                          transaction::Transaction* txn = nullptr);
    [[nodiscard]] Result<IndexInfo*> add_index(std::string_view table_name, IndexInfo idx,
                                               transaction::Transaction* txn = nullptr);
    [[nodiscard]] Result<std::pair<std::string, IndexInfo>> drop_index(
        std::string_view index_name, transaction::Transaction* txn = nullptr);
    [[nodiscard]] Result<void> rename_table(std::string_view old_name, std::string_view new_name,
                                            transaction::Transaction* txn = nullptr);
    [[nodiscard]] Result<void> update_table_heap_pages(TableInfo& table, PageID first_pid,
                                                       PageID last_pid,
                                                       transaction::Transaction* txn = nullptr);
    [[nodiscard]] Result<void> update_index_root(TableInfo& table, std::size_t idx_pos,
                                                 PageID new_root,
                                                 transaction::Transaction* txn = nullptr);
    [[nodiscard]] PageID get_table_first_heap_page(std::string_view table_name) const noexcept;
    [[nodiscard]] PageID get_index_root_page(std::string_view table_name,
                                             std::size_t idx_pos) const noexcept;

    [[nodiscard]] std::shared_ptr<TableInfo> get_table(std::string_view table_name) noexcept;
    [[nodiscard]] std::shared_ptr<const TableInfo> get_table(
        std::string_view table_name) const noexcept;
    [[nodiscard]] std::vector<std::string> list_tables() const;
    [[nodiscard]] std::size_t table_count() const noexcept;

    [[nodiscard]] bool index_exists(std::string_view index_name) const noexcept;

    [[nodiscard]] Result<void> create_view(ViewInfo view, bool or_replace,
                                           transaction::Transaction* txn = nullptr);
    [[nodiscard]] Result<void> drop_view(std::string_view view_name,
                                         transaction::Transaction* txn = nullptr);
    [[nodiscard]] std::optional<ViewInfo> get_view(std::string_view view_name) const;
    [[nodiscard]] std::vector<ViewInfo> list_views() const;

    [[nodiscard]] Result<void> create_trigger(TriggerInfo trigger,
                                              transaction::Transaction* txn = nullptr);
    [[nodiscard]] Result<void> drop_trigger(std::string_view trigger_name,
                                            transaction::Transaction* txn = nullptr);
    [[nodiscard]] std::optional<TriggerInfo> get_trigger(std::string_view trigger_name) const;
    [[nodiscard]] std::vector<TriggerInfo> list_triggers() const;
    [[nodiscard]] std::vector<TriggerInfo> triggers_for(std::string_view table_name,
                                                        TriggerTiming timing,
                                                        TriggerEvent event) const;

private:
    static constexpr std::size_t PAGE0_HEADER_SIZE = 24;
    static constexpr std::size_t OVERFLOW_HEADER_SIZE = 12;

    [[nodiscard]] Result<std::vector<std::byte>> serialize_catalog() const;
    [[nodiscard]] Result<void> deserialize_catalog(std::span<const std::byte> data);

    storage::BufferPool* buffer_pool_;
    transaction::TransactionManager* txn_manager_{nullptr};
    std::map<std::string, std::shared_ptr<TableInfo>> tables_;
    std::map<std::string, ViewInfo> views_;
    std::map<std::string, TriggerInfo> triggers_;
    mutable std::recursive_mutex mutex_;
};

} // namespace tinydb::query
