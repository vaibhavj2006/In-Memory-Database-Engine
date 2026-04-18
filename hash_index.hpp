#pragma once
#include <vector>
#include <list>
#include <optional>
#include <functional>
#include <stdexcept>
#include <cstdint>
#include <string>

namespace memdb {

// Extendible hashing with chained buckets and dynamic resizing
template<typename Key, typename Value,
         typename Hash = std::hash<Key>>
class HashIndex {
public:
    struct Entry {
        Key   key;
        Value value;
    };

private:
    struct Bucket {
        std::list<Entry> entries;
        size_t           local_depth = 0;
    };

    std::vector<std::shared_ptr<Bucket>> directory_;
    size_t global_depth_  = 1;
    size_t size_          = 0;
    size_t bucket_capacity_;
    Hash   hasher_;

    size_t dir_index(const Key& key) const {
        size_t h = hasher_(key);
        return h & ((1ULL << global_depth_) - 1);
    }

    void split_bucket(size_t dir_idx) {
        auto old_bucket = directory_[dir_idx];
        old_bucket->local_depth++;

        if (old_bucket->local_depth > global_depth_) {
            // Double directory
            size_t old_size = directory_.size();
            directory_.resize(old_size * 2);
            for (size_t i = 0; i < old_size; ++i)
                directory_[i + old_size] = directory_[i];
            global_depth_++;
        }

        auto new_bucket = std::make_shared<Bucket>();
        new_bucket->local_depth = old_bucket->local_depth;

        // Redistribute entries
        std::list<Entry> old_entries = std::move(old_bucket->entries);
        old_bucket->entries.clear();

        size_t mask = (1ULL << old_bucket->local_depth) - 1;
        size_t new_pattern = dir_idx & mask;

        for (auto& e : old_entries) {
            size_t h = hasher_(e.key) & mask;
            if (h == new_pattern)
                old_bucket->entries.push_back(std::move(e));
            else
                new_bucket->entries.push_back(std::move(e));
        }

        // Remap directory pointers
        size_t step = 1ULL << old_bucket->local_depth;
        size_t base = dir_idx & (step - 1);
        for (size_t i = base; i < directory_.size(); i += step) {
            size_t h = i & mask;
            directory_[i] = (h == new_pattern) ? old_bucket : new_bucket;
        }
    }

public:
    explicit HashIndex(size_t bucket_cap = 4)
        : bucket_capacity_(bucket_cap)
    {
        directory_.resize(2);
        directory_[0] = std::make_shared<Bucket>();
        directory_[1] = std::make_shared<Bucket>();
        directory_[0]->local_depth = 1;
        directory_[1]->local_depth = 1;
    }

    // Insert — overwrites if key exists
    void insert(Key key, Value value) {
        size_t idx = dir_index(key);
        auto&  bkt = directory_[idx];

        // Update if exists
        for (auto& e : bkt->entries) {
            if (e.key == key) { e.value = std::move(value); return; }
        }

        // Insert new entry
        bkt->entries.push_back({std::move(key), std::move(value)});
        ++size_;

        if (bkt->entries.size() > bucket_capacity_)
            split_bucket(idx);
    }

    Value* find(const Key& key) {
        size_t idx = dir_index(key);
        for (auto& e : directory_[idx]->entries)
            if (e.key == key) return &e.value;
        return nullptr;
    }

    bool remove(const Key& key) {
        size_t idx = dir_index(key);
        auto& entries = directory_[idx]->entries;
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            if (it->key == key) {
                entries.erase(it);
                --size_;
                return true;
            }
        }
        return false;
    }

    size_t size()         const { return size_; }
    size_t global_depth() const { return global_depth_; }
    size_t dir_size()     const { return directory_.size(); }
};

} // namespace memdb
