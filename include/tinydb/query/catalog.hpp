#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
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
};

struct IndexInfo {
    std::string name;
    std::string table_name;
    std::string column_name;
    uint32_t column_index{0};
    DataType key_type{DataType::INT64};
    PageID root_page_id{INVALID_PAGE_ID};
    bool is_unique{false};
};

struct TableInfo {
    std::string name;
    std::vector<ColumnDef> columns;
    PageID first_heap_page_id{INVALID_PAGE_ID};
    PageID last_heap_page_id{INVALID_PAGE_ID};
    std::vector<IndexInfo> indexes;

    [[nodiscard]] std::optional<std::size_t> find_column(std::string_view col_name) const noexcept;
    [[nodiscard]] const IndexInfo* find_index_for_column(std::size_t col_idx) const noexcept;
    [[nodiscard]] IndexInfo* find_index_by_name(std::string_view idx_name) noexcept;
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

    [[nodiscard]] std::shared_ptr<TableInfo> get_table(std::string_view table_name) noexcept;
    [[nodiscard]] std::shared_ptr<const TableInfo> get_table(
        std::string_view table_name) const noexcept;
    [[nodiscard]] std::vector<std::string> list_tables() const;
    [[nodiscard]] std::size_t table_count() const noexcept
    {
        std::lock_guard lock(mutex_);
        return tables_.size();
    }

    [[nodiscard]] bool index_exists(std::string_view index_name) const noexcept;

private:
    static constexpr std::size_t PAGE0_HEADER_SIZE = 24;
    static constexpr std::size_t OVERFLOW_HEADER_SIZE = 12;

    [[nodiscard]] Result<std::vector<std::byte>> serialize_catalog() const;
    [[nodiscard]] Result<void> deserialize_catalog(std::span<const std::byte> data);

    storage::BufferPool* buffer_pool_;
    transaction::TransactionManager* txn_manager_{nullptr};
    std::map<std::string, std::shared_ptr<TableInfo>> tables_;
    mutable std::recursive_mutex mutex_;
};

} // namespace tinydb::query
