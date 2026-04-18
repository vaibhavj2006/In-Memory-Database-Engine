#pragma once
#include "btree.hpp"
#include "hash_index.hpp"
#include "transaction.hpp"

#include <shared_mutex>
#include <unordered_map>
#include <string>
#include <optional>
#include <stdexcept>
#include <sstream>

namespace memdb {

// Row stored in the engine
struct Row {
    std::string key;
    std::string value;
    uint64_t    version = 0;   // incremented on every write (MVCC-lite)
    bool        deleted = false;
};

// The main storage engine.
// - Point lookups  → HashIndex  O(1) avg
// - Range queries  → BTree      O(log n + k)
// - All writes go through TransactionManager for locking + WAL
class StorageEngine {
    // Primary storage: key → Row
    HashIndex<std::string, Row>       hash_;

    // Secondary index for range queries: key → key (indirection via hash_)
    BTree<std::string, std::string>   btree_;

    // One global latch protects structural changes (split/merge in btree)
    // Individual row reads use the transaction lock table.
    mutable std::shared_mutex         latch_;

    TransactionManager&               txn_mgr_;

public:
    explicit StorageEngine(TransactionManager& tm) : txn_mgr_(tm) {}

    // ---- CRUD --------------------------------------------------------------

    // Insert a new row under a transaction
    void insert(TxnId txn, const std::string& key, const std::string& value) {
        if (!txn_mgr_.is_active(txn))
            throw AbortException();

        txn_mgr_.lock_row(txn, key, LockMode::EXCLUSIVE);

        std::unique_lock lk(latch_);
        Row* existing = hash_.find(key);
        if (existing && !existing->deleted)
            throw std::runtime_error("Key already exists: " + key);

        std::string old_val = existing ? existing->value : "";
        txn_mgr_.log_write(txn, WalOp::INSERT, key, old_val, value);

        Row row{key, value, 0, false};
        hash_.insert(key, row);
        btree_.insert(key, key);
    }

    // Read — uses shared lock (multiple readers OK)
    std::optional<std::string> read(TxnId txn, const std::string& key) {
        if (!txn_mgr_.is_active(txn))
            throw AbortException();

        txn_mgr_.lock_row(txn, key, LockMode::SHARED);

        std::shared_lock lk(latch_);
        Row* row = hash_.find(key);
        if (!row || row->deleted) return std::nullopt;
        return row->value;
    }

    // Update existing row
    bool update(TxnId txn, const std::string& key, const std::string& new_value) {
        if (!txn_mgr_.is_active(txn))
            throw AbortException();

        txn_mgr_.lock_row(txn, key, LockMode::EXCLUSIVE);

        std::unique_lock lk(latch_);
        Row* row = hash_.find(key);
        if (!row || row->deleted) return false;

        txn_mgr_.log_write(txn, WalOp::UPDATE, key, row->value, new_value);
        row->value = new_value;
        row->version++;
        return true;
    }

    // Soft-delete
    bool remove(TxnId txn, const std::string& key) {
        if (!txn_mgr_.is_active(txn))
            throw AbortException();

        txn_mgr_.lock_row(txn, key, LockMode::EXCLUSIVE);

        std::unique_lock lk(latch_);
        Row* row = hash_.find(key);
        if (!row || row->deleted) return false;

        txn_mgr_.log_write(txn, WalOp::DELETE, key, row->value, "");
        row->deleted = true;
        row->version++;
        btree_.remove(key);
        return true;
    }

    // Range scan [lo, hi] inclusive — uses BTree for key enumeration
    std::vector<Row> range_scan(TxnId txn,
                                const std::string& lo,
                                const std::string& hi) {
        if (!txn_mgr_.is_active(txn))
            throw AbortException();

        std::shared_lock lk(latch_);
        auto keys = btree_.range(lo, hi);

        std::vector<Row> results;
        results.reserve(keys.size());
        for (auto& rec : keys) {
            // Acquire shared lock per key (outside latch to avoid deadlock)
            lk.unlock();
            txn_mgr_.lock_row(txn, rec.key, LockMode::SHARED);
            lk.lock();

            Row* row = hash_.find(rec.key);
            if (row && !row->deleted)
                results.push_back(*row);
        }
        return results;
    }

    // ---- Diagnostics -------------------------------------------------------

    size_t size() const {
        std::shared_lock lk(latch_);
        return hash_.size();
    }

    std::string wal_dump() const {
        std::ostringstream oss;
        for (auto& r : txn_mgr_.wal().all()) {
            oss << "[LSN " << r.lsn << "] txn=" << r.txn_id
                << " op=";
            switch (r.op) {
                case WalOp::INSERT: oss << "INSERT"; break;
                case WalOp::UPDATE: oss << "UPDATE"; break;
                case WalOp::DELETE: oss << "DELETE"; break;
            }
            oss << " key=" << r.key
                << " old=\"" << r.old_value << "\""
                << " new=\"" << r.new_value << "\"\n";
        }
        return oss.str();
    }
};

} // namespace memdb
