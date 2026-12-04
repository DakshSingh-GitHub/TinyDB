#include "tinydb/index/bplus_tree.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <unordered_set>

#include "tinydb/common/serializer.hpp"
#include "tinydb/storage/slotted_page.hpp"

namespace tinydb::index {

// ---- Helpers ----

int BPlusTree::compare_composite(const CompositeKey& a, const CompositeKey& b) noexcept
{
    const int kcmp = compare_keys(a.key, b.key);
    if (kcmp != 0) {
        return kcmp;
    }
    if (a.rid.page_id < b.rid.page_id) {
        return -1;
    }
    if (a.rid.page_id > b.rid.page_id) {
        return 1;
    }
    if (a.rid.slot_id < b.rid.slot_id) {
        return -1;
    }
    if (a.rid.slot_id > b.rid.slot_id) {
        return 1;
    }
    return 0;
}

std::size_t BPlusTree::node_payload_size(const Node& node) noexcept
{
    std::size_t size = 0;
    if (node.is_leaf) {
        for (const auto& entry : node.leaf_entries) {
            size += serialized_value_size(entry.key) + 6; // RID is 4 + 2 bytes
        }
    } else {
        for (const auto& ck : node.internal_keys) {
            size += serialized_value_size(ck.key) + 6;
        }
        size += node.children.size() * 4;
    }
    return size;
}

bool BPlusTree::node_overflows(const Node& node) const noexcept
{
    const std::size_t count = node.is_leaf ? node.leaf_entries.size() : node.internal_keys.size();
    if (max_order_ > 0 && count > max_order_) {
        return true;
    }
    return node_payload_size(node) > MAX_PAYLOAD_BYTES;
}

bool BPlusTree::node_underflows(const Node& node) const noexcept
{
    if (node.parent_page_id == INVALID_PAGE_ID) {
        return false; // Root never underflows in the standard sense.
    }
    const std::size_t count = node.is_leaf ? node.leaf_entries.size() : node.internal_keys.size();
    if (max_order_ > 0) {
        const std::size_t min_keys = std::max<std::size_t>(1, max_order_ / 2);
        return count < min_keys;
    }
    return count == 0 || (node_payload_size(node) < MAX_PAYLOAD_BYTES / 4 && count < 4);
}

bool BPlusTree::can_borrow_from(const Node& sibling) const noexcept
{
    const std::size_t count =
        sibling.is_leaf ? sibling.leaf_entries.size() : sibling.internal_keys.size();
    if (max_order_ > 0) {
        const std::size_t min_keys = std::max<std::size_t>(1, max_order_ / 2);
        return count > min_keys;
    }
    return count > 1 && node_payload_size(sibling) > MAX_PAYLOAD_BYTES / 3;
}

bool BPlusTree::can_merge(const Node& left, const Node& right,
                          const CompositeKey* pull_down_key) const noexcept
{
    if (left.is_leaf) {
        const std::size_t combined_count = left.leaf_entries.size() + right.leaf_entries.size();
        if (max_order_ > 0 && combined_count > max_order_) {
            return false;
        }
        return node_payload_size(left) + node_payload_size(right) <= MAX_PAYLOAD_BYTES;
    }
    const std::size_t combined_count =
        left.internal_keys.size() + right.internal_keys.size() + 1;
    if (max_order_ > 0 && combined_count > max_order_) {
        return false;
    }
    const std::size_t pull_bytes =
        pull_down_key != nullptr ? (serialized_value_size(pull_down_key->key) + 6) : 0;
    return node_payload_size(left) + node_payload_size(right) + pull_bytes <= MAX_PAYLOAD_BYTES;
}

// ---- Construction ----

BPlusTree::BPlusTree(storage::BufferPool* buffer_pool, PageID root_page_id, DataType key_type,
                     bool unique, transaction::TransactionManager* txn_manager,
                     RootChangeCallback on_root_change, std::size_t max_order)
    : buffer_pool_(buffer_pool)
    , root_page_id_(root_page_id)
    , key_type_(key_type)
    , unique_(unique)
    , txn_manager_(txn_manager)
    , on_root_change_(std::move(on_root_change))
    , max_order_(max_order)
{}

Result<BPlusTree> BPlusTree::create(storage::BufferPool* buffer_pool, DataType key_type,
                                    bool unique, transaction::TransactionManager* txn_manager,
                                    transaction::Transaction* txn,
                                    RootChangeCallback on_root_change, std::size_t max_order)
{
    BPlusTree tree(buffer_pool, INVALID_PAGE_ID, key_type, unique, txn_manager,
                   std::move(on_root_change), max_order);
    auto root = tree.allocate_node(true, txn);
    if (!root) {
        return std::unexpected(root.error());
    }
    tree.root_page_id_ = root->page_id;
    return tree;
}

// ---- Page Serialization ----

Result<BPlusTree::Node> BPlusTree::read_node(PageID page_id) const
{
    auto guard = buffer_pool_->fetch_page_read(page_id);
    if (!guard) {
        return std::unexpected(guard.error());
    }
    BinaryReader r(guard->data());

    auto lsn = r.read_u64();
    (void)lsn;
    auto stored_pid = r.read_u32();
    auto parent_pid = r.read_u32();
    auto next_pid = r.read_u32();
    auto prev_pid = r.read_u32();
    auto is_leaf = r.read_u16();
    auto key_count = r.read_u16();
    auto ktype = r.read_u8();
    auto is_uniq = r.read_u8();
    auto reserved = r.read_u16();
    (void)reserved;

    if (!stored_pid || !parent_pid || !next_pid || !prev_pid || !is_leaf || !key_count || !ktype ||
        !is_uniq) {
        return make_error(ErrorCode::CorruptPage, "Failed to read B+ Tree node header");
    }

    if (*stored_pid != page_id) {
        return make_error(ErrorCode::CorruptPage, "B+ Tree node page ID mismatch");
    }
    if (*is_leaf > 1U) {
        return make_error(ErrorCode::CorruptPage, "Invalid B+ Tree node is_leaf flag");
    }

    // Minimum serialized entry is 1-byte Value tag + 6-byte RID.
    constexpr std::size_t kMinEntryBytes = 7;
    const std::size_t max_entries =
        (*is_leaf != 0U) ? (MAX_PAYLOAD_BYTES / kMinEntryBytes)
                         : ((MAX_PAYLOAD_BYTES >= sizeof(PageID))
                                ? ((MAX_PAYLOAD_BYTES - sizeof(PageID)) /
                                   (kMinEntryBytes + sizeof(PageID)))
                                : 0);
    if (static_cast<std::size_t>(*key_count) > max_entries) {
        return make_error(ErrorCode::CorruptPage,
                          "B+ Tree node key_count exceeds PAGE_SIZE bounds");
    }

    Node node{};
    node.page_id = page_id;
    node.parent_page_id = *parent_pid;
    node.next_page_id = *next_pid;
    node.prev_page_id = *prev_pid;
    node.is_leaf = (*is_leaf != 0U);
    node.key_type = static_cast<DataType>(*ktype);
    node.is_unique = (*is_uniq != 0U);

    if (node.is_leaf) {
        node.leaf_entries.reserve(*key_count);
        for (uint16_t i = 0; i < *key_count; ++i) {
            auto k = r.read_value();
            auto rid = r.read_rid();
            if (!k || !rid) {
                return make_error(ErrorCode::CorruptPage, "Corrupt B+ Tree leaf entry");
            }
            node.leaf_entries.push_back(IndexEntry{std::move(*k), *rid});
        }
    } else {
        node.internal_keys.reserve(*key_count);
        for (uint16_t i = 0; i < *key_count; ++i) {
            auto k = r.read_value();
            auto rid = r.read_rid();
            if (!k || !rid) {
                return make_error(ErrorCode::CorruptPage, "Corrupt B+ Tree internal key");
            }
            node.internal_keys.push_back(CompositeKey{std::move(*k), *rid});
        }
        node.children.reserve(static_cast<std::size_t>(*key_count) + 1);
        for (std::size_t i = 0; i <= *key_count; ++i) {
            auto child = r.read_u32();
            if (!child) {
                return make_error(ErrorCode::CorruptPage, "Corrupt B+ Tree child PageID");
            }
            node.children.push_back(*child);
        }
    }

    return node;
}

Result<void> BPlusTree::write_node(const Node& node, transaction::Transaction* txn)
{
    auto guard = buffer_pool_->fetch_page_write(node.page_id);
    if (!guard) {
        return std::unexpected(guard.error());
    }

    std::array<std::byte, PAGE_SIZE> before_image{};
    if (txn != nullptr && txn_manager_ != nullptr) {
        std::memcpy(before_image.data(), guard->const_data().data(), PAGE_SIZE);
    }

    const LSN existing_lsn = storage::read_page_lsn(guard->const_data());
    std::memset(guard->data().data(), 0, PAGE_SIZE);

    BinaryWriter w(guard->data());
    const uint16_t key_count = static_cast<uint16_t>(
        node.is_leaf ? node.leaf_entries.size() : node.internal_keys.size());

    if (auto r = w.write_u64(existing_lsn); !r) return r;
    if (auto r = w.write_u32(node.page_id); !r) return r;
    if (auto r = w.write_u32(node.parent_page_id); !r) return r;
    if (auto r = w.write_u32(node.next_page_id); !r) return r;
    if (auto r = w.write_u32(node.prev_page_id); !r) return r;
    if (auto r = w.write_u16(node.is_leaf ? 1U : 0U); !r) return r;
    if (auto r = w.write_u16(key_count); !r) return r;
    if (auto r = w.write_u8(static_cast<uint8_t>(node.key_type)); !r) return r;
    if (auto r = w.write_u8(node.is_unique ? 1U : 0U); !r) return r;
    if (auto r = w.write_u16(0U); !r) return r;

    if (node.is_leaf) {
        for (const auto& entry : node.leaf_entries) {
            if (auto r = w.write_value(entry.key); !r) return r;
            if (auto r = w.write_rid(entry.rid); !r) return r;
        }
    } else {
        for (const auto& ck : node.internal_keys) {
            if (auto r = w.write_value(ck.key); !r) return r;
            if (auto r = w.write_rid(ck.rid); !r) return r;
        }
        for (PageID child : node.children) {
            if (auto r = w.write_u32(child); !r) return r;
        }
    }

    if (txn != nullptr && txn_manager_ != nullptr) {
        auto lsn = txn_manager_->log_page_write(*txn, node.page_id, before_image,
                                                guard->const_data());
        if (!lsn) {
            return std::unexpected(lsn.error());
        }
        storage::write_page_lsn(guard->data(), *lsn);
    }
    return {};
}

Result<BPlusTree::Node> BPlusTree::allocate_node(bool is_leaf, transaction::Transaction* txn)
{
    PageID pid = INVALID_PAGE_ID;
    {
        auto guard = buffer_pool_->new_page(pid);
        if (!guard) {
            return std::unexpected(guard.error());
        }
    }

    Node node{};
    node.page_id = pid;
    node.parent_page_id = INVALID_PAGE_ID;
    node.next_page_id = INVALID_PAGE_ID;
    node.prev_page_id = INVALID_PAGE_ID;
    node.is_leaf = is_leaf;
    node.key_type = key_type_;
    node.is_unique = unique_;

    if (auto res = write_node(node, txn); !res) {
        return std::unexpected(res.error());
    }
    return node;
}

Result<void> BPlusTree::set_root(PageID new_root)
{
    root_page_id_ = new_root;
    if (on_root_change_) {
        return on_root_change_(new_root);
    }
    return {};
}

Result<void> BPlusTree::update_parent_pointer(PageID child_id, PageID new_parent_id,
                                              transaction::Transaction* txn)
{
    auto child = read_node(child_id);
    if (!child) {
        return std::unexpected(child.error());
    }
    child->parent_page_id = new_parent_id;
    return write_node(*child, txn);
}

// ---- Tree Traversal ----

Result<PageID> BPlusTree::find_leaf_page(const CompositeKey& target) const
{
    constexpr std::size_t kMaxTreeDepth = 64;
    std::unordered_set<PageID> visited;
    PageID cur_id = root_page_id_;
    while (cur_id != INVALID_PAGE_ID) {
        if (!visited.insert(cur_id).second || visited.size() > kMaxTreeDepth) {
            return make_error(ErrorCode::CorruptPage,
                              "Cycle or excessive depth in B+ Tree traversal");
        }
        auto node = read_node(cur_id);
        if (!node) {
            return std::unexpected(node.error());
        }
        if (node->is_leaf) {
            return cur_id;
        }
        // Binary search internal keys: find first separator > target.
        auto it = std::upper_bound(
            node->internal_keys.begin(), node->internal_keys.end(), target,
            [](const CompositeKey& t, const CompositeKey& sep) {
                return compare_composite(t, sep) < 0;
            });
        const std::size_t child_idx =
            static_cast<std::size_t>(std::distance(node->internal_keys.begin(), it));
        if (child_idx >= node->children.size()) {
            return make_error(ErrorCode::CorruptPage,
                              "Internal B+ Tree node child index out of bounds");
        }
        cur_id = node->children[child_idx];
    }
    return make_error(ErrorCode::CorruptPage, "B+ Tree has INVALID_PAGE_ID root");
}

Result<PageID> BPlusTree::find_leftmost_leaf() const
{
    constexpr std::size_t kMaxTreeDepth = 64;
    std::unordered_set<PageID> visited;
    PageID cur_id = root_page_id_;
    while (cur_id != INVALID_PAGE_ID) {
        if (!visited.insert(cur_id).second || visited.size() > kMaxTreeDepth) {
            return make_error(ErrorCode::CorruptPage,
                              "Cycle or excessive depth in B+ Tree traversal");
        }
        auto node = read_node(cur_id);
        if (!node) {
            return std::unexpected(node.error());
        }
        if (node->is_leaf) {
            return cur_id;
        }
        if (node->children.empty()) {
            return make_error(ErrorCode::CorruptPage, "Internal B+ Tree node has no children");
        }
        cur_id = node->children.front();
    }
    return make_error(ErrorCode::CorruptPage, "B+ Tree has INVALID_PAGE_ID root");
}

// ---- Lookup ----

Result<std::optional<RID>> BPlusTree::find(const Value& key) const
{
    const CompositeKey probe{key, RID{0, 0}};
    auto leaf_id = find_leaf_page(probe);
    if (!leaf_id) {
        return std::unexpected(leaf_id.error());
    }

    std::unordered_set<PageID> visited_leaves;
    PageID cur = *leaf_id;
    while (cur != INVALID_PAGE_ID) {
        if (!visited_leaves.insert(cur).second) {
            return make_error(ErrorCode::CorruptPage, "Cycle detected in B+ Tree leaf chain");
        }
        auto leaf = read_node(cur);
        if (!leaf) {
            return std::unexpected(leaf.error());
        }
        if (!leaf->is_leaf) {
            return make_error(ErrorCode::CorruptPage,
                              "Non-leaf page encountered in B+ Tree leaf chain");
        }
        auto it = std::lower_bound(
            leaf->leaf_entries.begin(), leaf->leaf_entries.end(), key,
            [](const IndexEntry& entry, const Value& k) {
                return compare_keys(entry.key, k) < 0;
            });
        if (it != leaf->leaf_entries.end()) {
            if (compare_keys(it->key, key) == 0) {
                return it->rid;
            }
            return std::nullopt;
        }
        cur = leaf->next_page_id;
    }
    return std::nullopt;
}

Result<std::vector<RID>> BPlusTree::find_all(const Value& key) const
{
    std::vector<RID> results;
    auto iter = range_scan(key, key, true, true);
    while (true) {
        auto item = iter.next();
        if (!item) {
            return std::unexpected(item.error());
        }
        if (!item->has_value()) {
            break;
        }
        results.push_back((*item)->rid);
    }
    return results;
}

// ---- Insert & Split ----

Result<void> BPlusTree::insert(const Value& key, RID rid, transaction::Transaction* txn)
{
    if (unique_) {
        auto existing = find(key);
        if (!existing) {
            return std::unexpected(existing.error());
        }
        if (existing->has_value()) {
            return make_error(ErrorCode::DuplicateKey,
                              "Duplicate key violation in unique index: " + value_to_string(key));
        }
    }

    const CompositeKey target{key, rid};
    auto leaf_id = find_leaf_page(target);
    if (!leaf_id) {
        return std::unexpected(leaf_id.error());
    }

    auto leaf_res = read_node(*leaf_id);
    if (!leaf_res) {
        return std::unexpected(leaf_res.error());
    }
    Node& leaf = *leaf_res;

    auto pos = std::lower_bound(
        leaf.leaf_entries.begin(), leaf.leaf_entries.end(), target,
        [](const IndexEntry& e, const CompositeKey& t) {
            return compare_composite(CompositeKey{e.key, e.rid}, t) < 0;
        });

    if (pos != leaf.leaf_entries.end() &&
        compare_composite(CompositeKey{pos->key, pos->rid}, target) == 0) {
        return make_error(ErrorCode::DuplicateKey, "Duplicate (key, RID) entry in B+ Tree");
    }

    leaf.leaf_entries.insert(pos, IndexEntry{key, rid});

    if (!node_overflows(leaf)) {
        return write_node(leaf, txn);
    }

    // Split leaf node into left (leaf) and right (new_leaf).
    auto right_res = allocate_node(true, txn);
    if (!right_res) {
        return std::unexpected(right_res.error());
    }
    Node right = std::move(*right_res);

    const std::size_t mid = leaf.leaf_entries.size() / 2;
    right.leaf_entries.assign(leaf.leaf_entries.begin() + static_cast<std::ptrdiff_t>(mid),
                              leaf.leaf_entries.end());
    leaf.leaf_entries.erase(leaf.leaf_entries.begin() + static_cast<std::ptrdiff_t>(mid),
                            leaf.leaf_entries.end());

    // Maintain doubly-linked leaf chain.
    right.next_page_id = leaf.next_page_id;
    right.prev_page_id = leaf.page_id;
    right.parent_page_id = leaf.parent_page_id;
    leaf.next_page_id = right.page_id;

    if (right.next_page_id != INVALID_PAGE_ID) {
        auto old_next = read_node(right.next_page_id);
        if (!old_next) {
            return std::unexpected(old_next.error());
        }
        old_next->prev_page_id = right.page_id;
        if (auto res = write_node(*old_next, txn); !res) {
            return res;
        }
    }

    if (auto res = write_node(leaf, txn); !res) {
        return res;
    }
    if (auto res = write_node(right, txn); !res) {
        return res;
    }

    const CompositeKey sep_key{right.leaf_entries.front().key, right.leaf_entries.front().rid};
    return insert_into_parent(leaf.page_id, sep_key, right.page_id, txn);
}

Result<void> BPlusTree::insert_into_parent(PageID left_id, const CompositeKey& sep_key,
                                           PageID right_id, transaction::Transaction* txn)
{
    auto left_res = read_node(left_id);
    if (!left_res) {
        return std::unexpected(left_res.error());
    }
    const PageID parent_id = left_res->parent_page_id;

    if (parent_id == INVALID_PAGE_ID) {
        // Create new root internal node.
        auto new_root_res = allocate_node(false, txn);
        if (!new_root_res) {
            return std::unexpected(new_root_res.error());
        }
        Node new_root = std::move(*new_root_res);
        new_root.internal_keys.push_back(sep_key);
        new_root.children.push_back(left_id);
        new_root.children.push_back(right_id);

        if (auto res = write_node(new_root, txn); !res) {
            return res;
        }
        if (auto res = update_parent_pointer(left_id, new_root.page_id, txn); !res) {
            return res;
        }
        if (auto res = update_parent_pointer(right_id, new_root.page_id, txn); !res) {
            return res;
        }
        return set_root(new_root.page_id);
    }

    auto parent_res = read_node(parent_id);
    if (!parent_res) {
        return std::unexpected(parent_res.error());
    }
    Node& parent = *parent_res;

    auto child_it = std::find(parent.children.begin(), parent.children.end(), left_id);
    if (child_it == parent.children.end()) {
        return make_error(ErrorCode::CorruptPage, "Left child missing from parent B+ Tree node");
    }
    const std::size_t idx =
        static_cast<std::size_t>(std::distance(parent.children.begin(), child_it));

    parent.internal_keys.insert(parent.internal_keys.begin() + static_cast<std::ptrdiff_t>(idx),
                                sep_key);
    parent.children.insert(parent.children.begin() + static_cast<std::ptrdiff_t>(idx + 1),
                           right_id);

    if (!node_overflows(parent)) {
        return write_node(parent, txn);
    }

    return split_internal(parent, txn);
}

Result<void> BPlusTree::split_internal(Node& node, transaction::Transaction* txn)
{
    auto right_res = allocate_node(false, txn);
    if (!right_res) {
        return std::unexpected(right_res.error());
    }
    Node right = std::move(*right_res);
    right.parent_page_id = node.parent_page_id;

    const std::size_t mid = node.internal_keys.size() / 2;
    const CompositeKey promoted = node.internal_keys[mid];

    right.internal_keys.assign(
        node.internal_keys.begin() + static_cast<std::ptrdiff_t>(mid + 1),
        node.internal_keys.end());
    right.children.assign(node.children.begin() + static_cast<std::ptrdiff_t>(mid + 1),
                          node.children.end());

    node.internal_keys.erase(node.internal_keys.begin() + static_cast<std::ptrdiff_t>(mid),
                             node.internal_keys.end());
    node.children.erase(node.children.begin() + static_cast<std::ptrdiff_t>(mid + 1),
                        node.children.end());

    if (auto res = write_node(node, txn); !res) {
        return res;
    }
    if (auto res = write_node(right, txn); !res) {
        return res;
    }

    for (PageID child_id : right.children) {
        if (auto res = update_parent_pointer(child_id, right.page_id, txn); !res) {
            return res;
        }
    }

    return insert_into_parent(node.page_id, promoted, right.page_id, txn);
}

// ---- Remove, Redistribute & Merge ----

Result<bool> BPlusTree::remove(const Value& key, transaction::Transaction* txn)
{
    auto found = find(key);
    if (!found) {
        return std::unexpected(found.error());
    }
    if (!found->has_value()) {
        return false;
    }
    return remove(key, **found, txn);
}

Result<bool> BPlusTree::remove(const Value& key, RID rid, transaction::Transaction* txn)
{
    const CompositeKey target{key, rid};
    auto leaf_id = find_leaf_page(target);
    if (!leaf_id) {
        return std::unexpected(leaf_id.error());
    }

    auto leaf_res = read_node(*leaf_id);
    if (!leaf_res) {
        return std::unexpected(leaf_res.error());
    }
    Node& leaf = *leaf_res;

    auto it = std::lower_bound(
        leaf.leaf_entries.begin(), leaf.leaf_entries.end(), target,
        [](const IndexEntry& e, const CompositeKey& t) {
            return compare_composite(CompositeKey{e.key, e.rid}, t) < 0;
        });

    if (it == leaf.leaf_entries.end() ||
        compare_composite(CompositeKey{it->key, it->rid}, target) != 0) {
        return false;
    }

    leaf.leaf_entries.erase(it);
    if (auto res = write_node(leaf, txn); !res) {
        return std::unexpected(res.error());
    }

    if (node_underflows(leaf)) {
        if (auto res = handle_underflow(leaf, txn); !res) {
            return std::unexpected(res.error());
        }
    }
    return true;
}

Result<void> BPlusTree::handle_underflow(Node& node, transaction::Transaction* txn)
{
    if (node.parent_page_id == INVALID_PAGE_ID) {
        // Root collapse: if internal root has 0 keys and 1 child, promote child.
        if (!node.is_leaf && node.internal_keys.empty() && node.children.size() == 1) {
            const PageID new_root_id = node.children.front();
            if (auto res = update_parent_pointer(new_root_id, INVALID_PAGE_ID, txn); !res) {
                return res;
            }
            return set_root(new_root_id);
        }
        return {};
    }

    auto parent_res = read_node(node.parent_page_id);
    if (!parent_res) {
        return std::unexpected(parent_res.error());
    }
    Node& parent = *parent_res;

    auto child_it = std::find(parent.children.begin(), parent.children.end(), node.page_id);
    if (child_it == parent.children.end()) {
        return make_error(ErrorCode::CorruptPage, "Underflowing node missing from parent");
    }
    const std::size_t idx =
        static_cast<std::size_t>(std::distance(parent.children.begin(), child_it));

    // 1. Try borrowing from left sibling.
    if (idx > 0) {
        auto left_res = read_node(parent.children[idx - 1]);
        if (!left_res) {
            return std::unexpected(left_res.error());
        }
        Node& left = *left_res;
        if (can_borrow_from(left)) {
            if (node.is_leaf) {
                const IndexEntry& candidate = left.leaf_entries.back();
                const std::size_t added = serialized_value_size(candidate.key) + 6;
                if (node_payload_size(node) + added <= MAX_PAYLOAD_BYTES) {
                    IndexEntry borrowed = candidate;
                    left.leaf_entries.pop_back();
                    node.leaf_entries.insert(node.leaf_entries.begin(), borrowed);
                    parent.internal_keys[idx - 1] = CompositeKey{borrowed.key, borrowed.rid};
                    if (auto r = write_node(left, txn); !r) return r;
                    if (auto r = write_node(node, txn); !r) return r;
                    return write_node(parent, txn);
                }
            } else {
                const CompositeKey& sep = parent.internal_keys[idx - 1];
                const std::size_t added = serialized_value_size(sep.key) + 6 + 4;
                if (node_payload_size(node) + added <= MAX_PAYLOAD_BYTES) {
                    CompositeKey sep_copy = sep;
                    CompositeKey promoted = left.internal_keys.back();
                    PageID moved_child = left.children.back();
                    left.internal_keys.pop_back();
                    left.children.pop_back();

                    node.internal_keys.insert(node.internal_keys.begin(), sep_copy);
                    node.children.insert(node.children.begin(), moved_child);
                    parent.internal_keys[idx - 1] = promoted;

                    if (auto r = write_node(left, txn); !r) return r;
                    if (auto r = write_node(node, txn); !r) return r;
                    if (auto r = write_node(parent, txn); !r) return r;
                    return update_parent_pointer(moved_child, node.page_id, txn);
                }
            }
        }
    }

    // 2. Try borrowing from right sibling.
    if (idx + 1 < parent.children.size()) {
        auto right_res = read_node(parent.children[idx + 1]);
        if (!right_res) {
            return std::unexpected(right_res.error());
        }
        Node& right = *right_res;
        if (can_borrow_from(right)) {
            if (node.is_leaf) {
                const IndexEntry& candidate = right.leaf_entries.front();
                const std::size_t added = serialized_value_size(candidate.key) + 6;
                if (node_payload_size(node) + added <= MAX_PAYLOAD_BYTES) {
                    IndexEntry borrowed = candidate;
                    right.leaf_entries.erase(right.leaf_entries.begin());
                    node.leaf_entries.push_back(borrowed);
                    parent.internal_keys[idx] = CompositeKey{
                        right.leaf_entries.front().key, right.leaf_entries.front().rid};
                    if (auto r = write_node(node, txn); !r) return r;
                    if (auto r = write_node(right, txn); !r) return r;
                    return write_node(parent, txn);
                }
            } else {
                const CompositeKey& sep = parent.internal_keys[idx];
                const std::size_t added = serialized_value_size(sep.key) + 6 + 4;
                if (node_payload_size(node) + added <= MAX_PAYLOAD_BYTES) {
                    CompositeKey sep_copy = sep;
                    CompositeKey promoted = right.internal_keys.front();
                    PageID moved_child = right.children.front();
                    right.internal_keys.erase(right.internal_keys.begin());
                    right.children.erase(right.children.begin());

                    node.internal_keys.push_back(sep_copy);
                    node.children.push_back(moved_child);
                    parent.internal_keys[idx] = promoted;

                    if (auto r = write_node(node, txn); !r) return r;
                    if (auto r = write_node(right, txn); !r) return r;
                    if (auto r = write_node(parent, txn); !r) return r;
                    return update_parent_pointer(moved_child, node.page_id, txn);
                }
            }
        }
    }

    // 3. Merge with left sibling if possible, else right sibling.
    if (idx > 0) {
        auto left_res = read_node(parent.children[idx - 1]);
        if (!left_res) {
            return std::unexpected(left_res.error());
        }
        Node& left = *left_res;
        const CompositeKey& sep = parent.internal_keys[idx - 1];
        if (can_merge(left, node, node.is_leaf ? nullptr : &sep)) {
            if (node.is_leaf) {
                left.leaf_entries.insert(left.leaf_entries.end(), node.leaf_entries.begin(),
                                         node.leaf_entries.end());
                left.next_page_id = node.next_page_id;
                if (node.next_page_id != INVALID_PAGE_ID) {
                    auto next_leaf = read_node(node.next_page_id);
                    if (!next_leaf) {
                        return std::unexpected(next_leaf.error());
                    }
                    next_leaf->prev_page_id = left.page_id;
                    if (auto r = write_node(*next_leaf, txn); !r) return r;
                }
            } else {
                left.internal_keys.push_back(sep);
                left.internal_keys.insert(left.internal_keys.end(), node.internal_keys.begin(),
                                          node.internal_keys.end());
                left.children.insert(left.children.end(), node.children.begin(),
                                     node.children.end());
                for (PageID child_id : node.children) {
                    if (auto r = update_parent_pointer(child_id, left.page_id, txn); !r) return r;
                }
            }

            parent.internal_keys.erase(parent.internal_keys.begin() +
                                       static_cast<std::ptrdiff_t>(idx - 1));
            parent.children.erase(parent.children.begin() + static_cast<std::ptrdiff_t>(idx));

            if (auto r = write_node(left, txn); !r) return r;
            if (auto r = write_node(parent, txn); !r) return r;

            if (parent.parent_page_id == INVALID_PAGE_ID || node_underflows(parent)) {
                return handle_underflow(parent, txn);
            }
            return {};
        }
    }

    if (idx + 1 < parent.children.size()) {
        auto right_res = read_node(parent.children[idx + 1]);
        if (!right_res) {
            return std::unexpected(right_res.error());
        }
        Node& right = *right_res;
        const CompositeKey& sep = parent.internal_keys[idx];
        if (can_merge(node, right, node.is_leaf ? nullptr : &sep)) {
            if (node.is_leaf) {
                node.leaf_entries.insert(node.leaf_entries.end(), right.leaf_entries.begin(),
                                         right.leaf_entries.end());
                node.next_page_id = right.next_page_id;
                if (right.next_page_id != INVALID_PAGE_ID) {
                    auto next_leaf = read_node(right.next_page_id);
                    if (!next_leaf) {
                        return std::unexpected(next_leaf.error());
                    }
                    next_leaf->prev_page_id = node.page_id;
                    if (auto r = write_node(*next_leaf, txn); !r) return r;
                }
            } else {
                node.internal_keys.push_back(sep);
                node.internal_keys.insert(node.internal_keys.end(), right.internal_keys.begin(),
                                          right.internal_keys.end());
                node.children.insert(node.children.end(), right.children.begin(),
                                     right.children.end());
                for (PageID child_id : right.children) {
                    if (auto r = update_parent_pointer(child_id, node.page_id, txn); !r) return r;
                }
            }

            parent.internal_keys.erase(parent.internal_keys.begin() +
                                       static_cast<std::ptrdiff_t>(idx));
            parent.children.erase(parent.children.begin() + static_cast<std::ptrdiff_t>(idx + 1));

            if (auto r = write_node(node, txn); !r) return r;
            if (auto r = write_node(parent, txn); !r) return r;

            if (parent.parent_page_id == INVALID_PAGE_ID || node_underflows(parent)) {
                return handle_underflow(parent, txn);
            }
            return {};
        }
    }

    // Variable-length key edge case where neither borrow nor merge fits without overflowing:
    // keeping a sparse node is structurally valid for B+ Trees.
    return {};
}

// ---- Range Scan Iterator ----

BPlusTree::RangeIterator::RangeIterator(const BPlusTree* tree, PageID start_leaf,
                                        std::optional<Value> low, std::optional<Value> high,
                                        bool low_inclusive, bool high_inclusive,
                                        std::optional<Error> init_error)
    : tree_(tree)
    , current_leaf_(start_leaf)
    , low_(std::move(low))
    , high_(std::move(high))
    , low_inclusive_(low_inclusive)
    , high_inclusive_(high_inclusive)
    , done_(start_leaf == INVALID_PAGE_ID && !init_error.has_value())
    , init_error_(std::move(init_error))
{}

Result<void> BPlusTree::RangeIterator::load_leaf(PageID page_id)
{
    if (page_id == INVALID_PAGE_ID) {
        done_ = true;
        current_entries_.clear();
        current_index_ = 0;
        return {};
    }
    if (!visited_leaves_.insert(page_id).second) {
        done_ = true;
        return make_error(ErrorCode::CorruptPage, "Cycle detected in B+ Tree leaf chain");
    }
    auto leaf = tree_->read_node(page_id);
    if (!leaf) {
        done_ = true;
        return std::unexpected(leaf.error());
    }
    if (!leaf->is_leaf) {
        done_ = true;
        return make_error(ErrorCode::CorruptPage,
                          "Non-leaf page encountered in B+ Tree leaf chain");
    }
    current_leaf_ = page_id;
    next_leaf_ = leaf->next_page_id;
    current_entries_ = std::move(leaf->leaf_entries);
    current_index_ = 0;
    return {};
}

Result<std::optional<IndexEntry>> BPlusTree::RangeIterator::next()
{
    if (init_error_.has_value()) {
        Error err = std::move(*init_error_);
        init_error_.reset();
        done_ = true;
        return std::unexpected(std::move(err));
    }
    if (done_ || tree_ == nullptr) {
        return std::nullopt;
    }

    if (!initialized_) {
        initialized_ = true;
        if (auto res = load_leaf(current_leaf_); !res) {
            return std::unexpected(res.error());
        }
        if (low_.has_value()) {
            // Fast-forward within the starting leaf via binary search.
            auto it = std::lower_bound(
                current_entries_.begin(), current_entries_.end(), *low_,
                [](const IndexEntry& e, const Value& bound) {
                    return compare_keys(e.key, bound) < 0;
                });
            current_index_ =
                static_cast<std::size_t>(std::distance(current_entries_.begin(), it));
        }
    }

    while (!done_) {
        while (current_index_ < current_entries_.size()) {
            const IndexEntry& entry = current_entries_[current_index_++];
            if (low_.has_value()) {
                const int cmp_low = compare_keys(entry.key, *low_);
                if (cmp_low < 0 || (!low_inclusive_ && cmp_low == 0)) {
                    continue;
                }
            }
            if (high_.has_value()) {
                const int cmp_high = compare_keys(entry.key, *high_);
                if (cmp_high > 0 || (!high_inclusive_ && cmp_high == 0)) {
                    done_ = true;
                    return std::nullopt;
                }
            }
            return entry;
        }
        if (next_leaf_ == INVALID_PAGE_ID) {
            done_ = true;
            return std::nullopt;
        }
        if (auto res = load_leaf(next_leaf_); !res) {
            return std::unexpected(res.error());
        }
    }
    return std::nullopt;
}

BPlusTree::RangeIterator BPlusTree::range_scan(std::optional<Value> low, std::optional<Value> high,
                                               bool low_inclusive, bool high_inclusive) const
{
    PageID start_leaf = INVALID_PAGE_ID;
    std::optional<Error> init_error;
    if (low.has_value()) {
        auto res = find_leaf_page(CompositeKey{*low, RID{0, 0}});
        if (res) {
            start_leaf = *res;
        } else {
            init_error = res.error();
        }
    } else {
        auto res = find_leftmost_leaf();
        if (res) {
            start_leaf = *res;
        } else {
            init_error = res.error();
        }
    }
    return RangeIterator(this, start_leaf, std::move(low), std::move(high), low_inclusive,
                         high_inclusive, std::move(init_error));
}

Result<std::size_t> BPlusTree::count_entries() const
{
    std::size_t count = 0;
    auto it = range_scan();
    while (true) {
        auto item = it.next();
        if (!item) {
            return std::unexpected(item.error());
        }
        if (!item->has_value()) {
            break;
        }
        ++count;
    }
    return count;
}

} // namespace tinydb::index
