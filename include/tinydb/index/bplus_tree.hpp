#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tinydb/common/config.hpp"
#include "tinydb/common/status.hpp"
#include "tinydb/common/types.hpp"
#include "tinydb/storage/buffer_pool.hpp"
#include "tinydb/transaction/transaction_manager.hpp"

namespace tinydb::index {

struct IndexEntry {
    Value key;
    RID rid;
};

class BPlusTree {
public:
    static constexpr std::size_t HEADER_SIZE = 32;
    static constexpr std::size_t MAX_PAYLOAD_BYTES = PAGE_SIZE - HEADER_SIZE;
    static constexpr uint16_t BTREE_FLAG_SLOTTED = 0x0100U;
    static constexpr uint16_t BTREE_FLAG_PACKED_FIXED = 0x0200U;
    static constexpr std::size_t PACKED_LEAF_ENTRY_SIZE = 14;
    static constexpr std::size_t PACKED_INTERNAL_ENTRY_SIZE = 18;
    static constexpr std::size_t SLOTTED_HEADER_EXTRA = 4;
    static constexpr std::size_t SLOTTED_SLOT_SIZE = 4;

    using RootChangeCallback = std::function<Result<void>(PageID new_root)>;

    // Range scan iterator over doubly-linked B+ Tree leaf pages.
    class RangeIterator {
    public:
        RangeIterator() = default;

        [[nodiscard]] Result<std::optional<IndexEntry>> next();
        [[nodiscard]] bool done() const noexcept { return done_; }

    private:
        friend class BPlusTree;

        RangeIterator(const BPlusTree* tree, PageID start_leaf, std::optional<Value> low,
                      std::optional<Value> high, bool low_inclusive, bool high_inclusive,
                      std::optional<Error> init_error = std::nullopt, bool descending = false);

        [[nodiscard]] Result<void> load_leaf(PageID page_id);

        const BPlusTree* tree_{nullptr};
        PageID current_leaf_{INVALID_PAGE_ID};
        PageID next_leaf_{INVALID_PAGE_ID};
        PageID prev_leaf_{INVALID_PAGE_ID};
        std::vector<IndexEntry> current_entries_;
        std::size_t current_index_{0};
        std::unordered_set<PageID> visited_leaves_;
        std::optional<Value> low_;
        std::optional<Value> high_;
        bool low_inclusive_{true};
        bool high_inclusive_{true};
        bool descending_{false};
        bool initialized_{false};
        bool done_{false};
        std::optional<Error> init_error_;
    };

    BPlusTree(storage::BufferPool* buffer_pool, PageID root_page_id, DataType key_type,
              bool unique = false, transaction::TransactionManager* txn_manager = nullptr,
              RootChangeCallback on_root_change = {}, std::size_t max_order = 0,
              std::shared_ptr<std::shared_mutex> shared_latch = nullptr);

    // Allocates and initializes an empty root leaf page for a new B+ Tree.
    [[nodiscard]] static Result<BPlusTree> create(
        storage::BufferPool* buffer_pool, DataType key_type, bool unique = false,
        transaction::TransactionManager* txn_manager = nullptr,
        transaction::Transaction* txn = nullptr, RootChangeCallback on_root_change = {},
        std::size_t max_order = 0, std::shared_ptr<std::shared_mutex> shared_latch = nullptr);

    [[nodiscard]] PageID root_page_id() const noexcept { return root_page_id_; }
    [[nodiscard]] DataType key_type() const noexcept { return key_type_; }
    [[nodiscard]] bool is_unique() const noexcept { return unique_; }

    [[nodiscard]] Result<void> insert(const Value& key, RID rid,
                                      transaction::Transaction* txn = nullptr);
    [[nodiscard]] Result<bool> remove(const Value& key, transaction::Transaction* txn = nullptr);
    [[nodiscard]] Result<bool> remove(const Value& key, RID rid,
                                      transaction::Transaction* txn = nullptr);

    [[nodiscard]] Result<std::optional<RID>> find(const Value& key) const;
    [[nodiscard]] Result<std::vector<RID>> find_all(const Value& key) const;

    [[nodiscard]] RangeIterator range_scan(std::optional<Value> low = std::nullopt,
                                           std::optional<Value> high = std::nullopt,
                                           bool low_inclusive = true,
                                           bool high_inclusive = true,
                                           bool descending = false) const;

    // Diagnostic/test helper: verifies tree height and returns total entry count.
    [[nodiscard]] Result<std::size_t> count_entries() const;

    // Collects all page IDs belonging to this B+ Tree (for DROP TABLE page reclamation).
    [[nodiscard]] Result<std::vector<PageID>> collect_all_pages() const;

    // Physiological ARIES Redo/Undo helpers for non-splitting B+ Tree leaf WAL records.
    [[nodiscard]] static Result<void> apply_leaf_insert(std::span<std::byte, PAGE_SIZE> page_bytes,
                                                        std::span<const std::byte> entry_bytes);
    [[nodiscard]] static Result<void> apply_leaf_delete(std::span<std::byte, PAGE_SIZE> page_bytes,
                                                        std::span<const std::byte> entry_bytes);

private:
    struct CompositeKey {
        Value key;
        RID rid;
    };

    struct Node {
        PageID page_id{INVALID_PAGE_ID};
        PageID parent_page_id{INVALID_PAGE_ID};
        PageID next_page_id{INVALID_PAGE_ID};
        PageID prev_page_id{INVALID_PAGE_ID};
        bool is_leaf{true};
        DataType key_type{DataType::INT64};
        bool is_unique{false};

        // Leaf entries (used when is_leaf == true)
        std::vector<IndexEntry> leaf_entries;

        // Internal node keys & children (used when is_leaf == false; children.size() == keys.size() + 1)
        std::vector<CompositeKey> internal_keys;
        std::vector<PageID> children;
    };

private:

    [[nodiscard]] static int compare_composite(const CompositeKey& a,
                                               const CompositeKey& b) noexcept;
    [[nodiscard]] static std::size_t node_payload_size(const Node& node) noexcept;

    [[nodiscard]] bool node_overflows(const Node& node) const noexcept;
    [[nodiscard]] bool node_underflows(const Node& node) const noexcept;
    [[nodiscard]] bool can_borrow_from(const Node& sibling) const noexcept;
    [[nodiscard]] bool can_merge(const Node& left, const Node& right,
                                 const CompositeKey* pull_down_key) const noexcept;

    [[nodiscard]] Result<Node> parse_node(PageID page_id,
                                          std::span<const std::byte, PAGE_SIZE> page_bytes) const;
    [[nodiscard]] Result<Node> read_node(PageID page_id) const;
    [[nodiscard]] Result<void> write_node_to_guard(const Node& node,
                                                   storage::WritePageGuard& guard,
                                                   transaction::Transaction* txn);
    [[nodiscard]] Result<void> write_leaf_physiological(const Node& node,
                                                        storage::WritePageGuard& guard,
                                                        transaction::Transaction* txn,
                                                        bool is_insert, const Value& key, RID rid);
    [[nodiscard]] Result<void> write_node(
        const Node& node, transaction::Transaction* txn,
        std::unordered_map<PageID, storage::WritePageGuard>* held_latches = nullptr);
    [[nodiscard]] Result<Node> allocate_node(bool is_leaf, transaction::Transaction* txn);

    [[nodiscard]] bool is_safe_for_insert(const Node& node,
                                          std::size_t extra_bytes = 64) const noexcept;
    [[nodiscard]] bool is_safe_for_remove(const Node& node) const noexcept;

    [[nodiscard]] Result<storage::ReadPageGuard> find_leaf_crabbed_read_raw(
        const CompositeKey& target) const;
    [[nodiscard]] Result<storage::ReadPageGuard> find_leftmost_leaf_crabbed_raw() const;
    [[nodiscard]] Result<storage::ReadPageGuard> find_rightmost_leaf_crabbed_raw() const;

    [[nodiscard]] Result<std::pair<storage::ReadPageGuard, Node>> find_leaf_crabbed_read(
        const CompositeKey& target) const;
    [[nodiscard]] Result<std::pair<storage::ReadPageGuard, Node>> find_leftmost_leaf_crabbed() const;
    [[nodiscard]] Result<std::pair<storage::ReadPageGuard, Node>> find_rightmost_leaf_crabbed() const;

    [[nodiscard]] Result<PageID> find_leaf_page(const CompositeKey& target) const;
    [[nodiscard]] Result<PageID> find_leftmost_leaf() const;
    [[nodiscard]] Result<PageID> find_rightmost_leaf() const;

    [[nodiscard]] Result<void> insert_into_parent(
        PageID left_id, const CompositeKey& sep_key, PageID right_id,
        transaction::Transaction* txn,
        std::unordered_map<PageID, storage::WritePageGuard>* held_latches = nullptr);
    [[nodiscard]] Result<void> split_internal(
        Node& node, transaction::Transaction* txn,
        std::unordered_map<PageID, storage::WritePageGuard>* held_latches = nullptr);
    [[nodiscard]] Result<void> handle_underflow(
        Node& node, transaction::Transaction* txn,
        std::unordered_map<PageID, storage::WritePageGuard>* held_latches = nullptr);
    [[nodiscard]] Result<void> update_parent_pointer(
        PageID child_id, PageID new_parent_id, transaction::Transaction* txn,
        std::unordered_map<PageID, storage::WritePageGuard>* held_latches = nullptr);
    [[nodiscard]] Result<void> set_root(PageID new_root);

    storage::BufferPool* buffer_pool_;
    PageID root_page_id_{INVALID_PAGE_ID};
    DataType key_type_{DataType::INT64};
    bool unique_{false};
    transaction::TransactionManager* txn_manager_{nullptr};
    RootChangeCallback on_root_change_;
    std::size_t max_order_{0};
    mutable std::shared_ptr<std::shared_mutex> tree_latch_{std::make_shared<std::shared_mutex>()};
};

} // namespace tinydb::index
