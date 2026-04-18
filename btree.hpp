#pragma once
#include <vector>
#include <optional>
#include <functional>
#include <memory>
#include <stdexcept>
#include <algorithm>
#include <string>

namespace memdb {

// B-Tree of order T (each node holds [T-1, 2T-1] keys except root)
template<typename Key, typename Value, int T = 4>
class BTree {
public:
    struct Record {
        Key   key;
        Value value;
    };

private:
    struct Node {
        std::vector<Record>              records;   // sorted by key
        std::vector<std::unique_ptr<Node>> children;
        bool leaf = true;

        bool is_full() const { return (int)records.size() == 2 * T - 1; }
    };

    std::unique_ptr<Node> root_;
    size_t size_ = 0;

    // ---- internal helpers -----------------------------------------------

    // Split child[i] of parent (child must be full)
    void split_child(Node* parent, int i) {
        auto& full_child = parent->children[i];
        auto  new_node   = std::make_unique<Node>();
        new_node->leaf   = full_child->leaf;

        // Median record moves up to parent
        Record median = std::move(full_child->records[T - 1]);

        // Right half goes to new_node
        new_node->records.assign(
            std::make_move_iterator(full_child->records.begin() + T),
            std::make_move_iterator(full_child->records.end()));
        full_child->records.resize(T - 1);

        if (!full_child->leaf) {
            new_node->children.assign(
                std::make_move_iterator(full_child->children.begin() + T),
                std::make_move_iterator(full_child->children.end()));
            full_child->children.resize(T);
        }

        // Insert median into parent
        parent->records.insert(parent->records.begin() + i, std::move(median));
        parent->children.insert(parent->children.begin() + i + 1, std::move(new_node));
    }

    void insert_non_full(Node* node, Record rec) {
        int i = (int)node->records.size() - 1;
        if (node->leaf) {
            node->records.push_back({});           // make space
            while (i >= 0 && rec.key < node->records[i].key) {
                node->records[i + 1] = std::move(node->records[i]);
                --i;
            }
            node->records[i + 1] = std::move(rec);
        } else {
            while (i >= 0 && rec.key < node->records[i].key) --i;
            ++i;
            if (node->children[i]->is_full()) {
                split_child(node, i);
                if (rec.key > node->records[i].key) ++i;
            }
            insert_non_full(node->children[i].get(), std::move(rec));
        }
    }

    // Find in-order predecessor (largest key in left subtree)
    Record* in_order_predecessor(Node* node) {
        while (!node->leaf)
            node = node->children.back().get();
        return &node->records.back();
    }

    // Find in-order successor (smallest key in right subtree)
    Record* in_order_successor(Node* node) {
        while (!node->leaf)
            node = node->children.front().get();
        return &node->records.front();
    }

    void fix_child(Node* parent, int idx);
    void delete_from_node(Node* node, const Key& key);

    // Range scan helper
    void range_scan(Node* node, const Key& lo, const Key& hi,
                    std::vector<Record>& out) const {
        if (!node) return;
        for (int i = 0; i < (int)node->records.size(); ++i) {
            if (!node->leaf)
                if (node->records[i].key > lo)
                    range_scan(node->children[i].get(), lo, hi, out);
            if (node->records[i].key >= lo && node->records[i].key <= hi)
                out.push_back(node->records[i]);
        }
        if (!node->leaf)
            if (node->records.back().key < hi || true)  // always check last child
                range_scan(node->children.back().get(), lo, hi, out);
    }

public:
    BTree() : root_(std::make_unique<Node>()) {}

    // ---- public API --------------------------------------------------------

    void insert(Key key, Value value) {
        if (root_->is_full()) {
            auto new_root      = std::make_unique<Node>();
            new_root->leaf     = false;
            new_root->children.push_back(std::move(root_));
            root_              = std::move(new_root);
            split_child(root_.get(), 0);
        }
        insert_non_full(root_.get(), {std::move(key), std::move(value)});
        ++size_;
    }

    // Returns pointer to value (nullptr if not found)
    Value* find(const Key& key) {
        Node* cur = root_.get();
        while (cur) {
            auto it = std::lower_bound(cur->records.begin(), cur->records.end(),
                                       key, [](const Record& r, const Key& k){ return r.key < k; });
            if (it != cur->records.end() && it->key == key) return &it->value;
            if (cur->leaf) return nullptr;
            cur = cur->children[it - cur->records.begin()].get();
        }
        return nullptr;
    }

    bool update(const Key& key, Value new_val) {
        Value* v = find(key);
        if (!v) return false;
        *v = std::move(new_val);
        return true;
    }

    bool remove(const Key& key) {
        bool found = find(key) != nullptr;
        if (!found) return false;
        delete_from_node(root_.get(), key);
        if (root_->records.empty() && !root_->leaf)
            root_ = std::move(root_->children[0]);
        --size_;
        return true;
    }

    std::vector<Record> range(const Key& lo, const Key& hi) const {
        std::vector<Record> out;
        range_scan(root_.get(), lo, hi, out);
        // deduplicate (range_scan may double-visit boundary)
        std::sort(out.begin(), out.end(), [](auto& a, auto& b){ return a.key < b.key; });
        out.erase(std::unique(out.begin(), out.end(),
                              [](auto& a, auto& b){ return a.key == b.key; }), out.end());
        return out;
    }

    size_t size() const { return size_; }
};

// --- fix_child and delete_from_node implementations ----------------------

template<typename Key, typename Value, int T>
void BTree<Key,Value,T>::fix_child(Node* parent, int idx) {
    // Try to borrow from left sibling
    if (idx > 0 && (int)parent->children[idx-1]->records.size() >= T) {
        auto& child = parent->children[idx];
        auto& left  = parent->children[idx-1];
        child->records.insert(child->records.begin(), parent->records[idx-1]);
        parent->records[idx-1] = left->records.back();
        left->records.pop_back();
        if (!left->leaf) {
            child->children.insert(child->children.begin(), std::move(left->children.back()));
            left->children.pop_back();
        }
        return;
    }
    // Try to borrow from right sibling
    if (idx < (int)parent->children.size()-1 &&
        (int)parent->children[idx+1]->records.size() >= T) {
        auto& child = parent->children[idx];
        auto& right = parent->children[idx+1];
        child->records.push_back(parent->records[idx]);
        parent->records[idx] = right->records.front();
        right->records.erase(right->records.begin());
        if (!right->leaf) {
            child->children.push_back(std::move(right->children.front()));
            right->children.erase(right->children.begin());
        }
        return;
    }
    // Merge with a sibling
    int left_idx = (idx > 0) ? idx - 1 : idx;
    auto& left  = parent->children[left_idx];
    auto& right = parent->children[left_idx + 1];
    left->records.push_back(parent->records[left_idx]);
    parent->records.erase(parent->records.begin() + left_idx);
    parent->children.erase(parent->children.begin() + left_idx + 1);
    for (auto& r : right->records) left->records.push_back(std::move(r));
    for (auto& c : right->children) left->children.push_back(std::move(c));
}

template<typename Key, typename Value, int T>
void BTree<Key,Value,T>::delete_from_node(Node* node, const Key& key) {
    auto it = std::lower_bound(node->records.begin(), node->records.end(),
                               key, [](const Record& r, const Key& k){ return r.key < k; });
    int idx = (int)(it - node->records.begin());

    if (it != node->records.end() && it->key == key) {
        if (node->leaf) {
            node->records.erase(it);
        } else {
            if ((int)node->children[idx]->records.size() >= T) {
                Record* pred = in_order_predecessor(node->children[idx].get());
                node->records[idx] = *pred;
                delete_from_node(node->children[idx].get(), pred->key);
            } else if ((int)node->children[idx+1]->records.size() >= T) {
                Record* succ = in_order_successor(node->children[idx+1].get());
                node->records[idx] = *succ;
                delete_from_node(node->children[idx+1].get(), succ->key);
            } else {
                fix_child(node, idx);
                delete_from_node(node->children[idx].get(), key);
            }
        }
    } else {
        if (node->leaf) return; // key not found
        if ((int)node->children[idx]->records.size() < T)
            fix_child(node, idx);
        // idx may have shifted after fix
        int new_idx = std::min(idx, (int)node->children.size()-1);
        delete_from_node(node->children[new_idx].get(), key);
    }
}

} // namespace memdb
