#pragma once
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <set>
#include <vector>
#include <mutex>
#include <shared_mutex>
#include <condition_variable>
#include <stdexcept>
#include <optional>
#include <string>
#include <chrono>
#include <functional>
#include <atomic>

namespace memdb {

using TxnId  = uint64_t;
using RowKey = std::string;

enum class LockMode { SHARED, EXCLUSIVE };

// Thrown when a transaction is chosen as the deadlock victim
class DeadlockException : public std::runtime_error {
public:
    explicit DeadlockException(TxnId victim)
        : std::runtime_error("Deadlock detected: transaction " +
                             std::to_string(victim) + " aborted as victim")
        , victim_id(victim) {}
    TxnId victim_id;
};

class AbortException : public std::runtime_error {
public:
    AbortException() : std::runtime_error("Transaction aborted") {}
};

// ---- Lock Table -----------------------------------------------------------
// Per-row lock manager with shared/exclusive modes and a wait-for graph
// for deadlock detection.

class LockTable {
public:
    struct LockRequest {
        TxnId    txn_id;
        LockMode mode;
        bool     granted = false;
    };

    struct LockQueue {
        std::list<LockRequest>  queue;        // granted first, then waiting
        int                     shared_count = 0;
        std::optional<TxnId>    exclusive_holder;
    };

private:
    std::mutex                              mu_;
    std::condition_variable                 cv_;
    std::unordered_map<RowKey, LockQueue>   lock_table_;

    // Wait-for graph: txn A waits for txn B => edge A->B
    std::unordered_map<TxnId, std::unordered_set<TxnId>> wait_for_;

    // Detect cycle starting from 'start', returning cycle member (victim)
    std::optional<TxnId> detect_cycle(TxnId start) {
        std::unordered_set<TxnId> visited, rec_stack;
        std::function<std::optional<TxnId>(TxnId)> dfs = [&](TxnId u) -> std::optional<TxnId> {
            visited.insert(u);
            rec_stack.insert(u);
            auto it = wait_for_.find(u);
            if (it != wait_for_.end()) {
                for (TxnId v : it->second) {
                    if (!visited.count(v)) {
                        auto r = dfs(v);
                        if (r) return r;
                    } else if (rec_stack.count(v)) {
                        return v; // cycle found, v is victim
                    }
                }
            }
            rec_stack.erase(u);
            return std::nullopt;
        };
        return dfs(start);
    }

    bool can_grant(const LockQueue& q, TxnId txn, LockMode mode) {
        if (mode == LockMode::SHARED)
            return !q.exclusive_holder.has_value() ||
                   q.exclusive_holder.value() == txn;
        // EXCLUSIVE: only if no other holder
        return q.shared_count == 0 &&
               (!q.exclusive_holder.has_value() ||
                q.exclusive_holder.value() == txn);
    }

public:
    // Acquire lock. Blocks until granted or deadlock detected.
    void acquire(TxnId txn, const RowKey& key, LockMode mode) {
        std::unique_lock<std::mutex> lk(mu_);
        auto& q = lock_table_[key];

        // Already granted to this txn?
        for (auto& req : q.queue) {
            if (req.txn_id == txn && req.granted) {
                if (mode == LockMode::EXCLUSIVE &&
                    req.mode == LockMode::SHARED) {
                    // Upgrade
                    if (q.shared_count == 1) {
                        req.mode = LockMode::EXCLUSIVE;
                        q.shared_count--;
                        q.exclusive_holder = txn;
                    }
                }
                return;
            }
        }

        LockRequest req{txn, mode, false};
        if (can_grant(q, txn, mode)) {
            req.granted = true;
            if (mode == LockMode::SHARED) q.shared_count++;
            else q.exclusive_holder = txn;
        }
        q.queue.push_back(req);

        if (!q.queue.back().granted) {
            // Build wait-for edges
            for (auto& r : q.queue) {
                if (r.granted && r.txn_id != txn)
                    wait_for_[txn].insert(r.txn_id);
            }
            // Deadlock check
            auto victim = detect_cycle(txn);
            if (victim) {
                // Remove the waiting request
                q.queue.remove_if([txn](const LockRequest& r){
                    return r.txn_id == txn && !r.granted;
                });
                wait_for_.erase(txn);
                throw DeadlockException(*victim);
            }

            cv_.wait(lk, [&]{
                auto& r = q.queue.back();
                return r.txn_id == txn && r.granted;
            });
            wait_for_.erase(txn);
        }
    }

    // Release all locks held by a transaction
    void release_all(TxnId txn) {
        std::unique_lock<std::mutex> lk(mu_);
        for (auto& [key, q] : lock_table_) {
            q.queue.remove_if([&](LockRequest& req) -> bool {
                if (req.txn_id != txn) return false;
                if (req.granted) {
                    if (req.mode == LockMode::SHARED) q.shared_count--;
                    else q.exclusive_holder.reset();
                }
                return true;
            });
            // Re-grant waiting requests
            for (auto& req : q.queue) {
                if (!req.granted && can_grant(q, req.txn_id, req.mode)) {
                    req.granted = true;
                    if (req.mode == LockMode::SHARED) q.shared_count++;
                    else q.exclusive_holder = req.txn_id;
                }
            }
        }
        wait_for_.erase(txn);
        cv_.notify_all();
    }
};

// ---- Write-Ahead Log (WAL) ------------------------------------------------

enum class WalOp { INSERT, UPDATE, DELETE };

struct WalRecord {
    TxnId      txn_id;
    WalOp      op;
    RowKey     key;
    std::string old_value;  // empty for INSERT
    std::string new_value;  // empty for DELETE
    uint64_t   lsn;         // log sequence number
};

class WAL {
    std::vector<WalRecord>  log_;
    std::mutex              mu_;
    std::atomic<uint64_t>   lsn_{0};
public:
    uint64_t append(WalRecord rec) {
        std::lock_guard<std::mutex> lk(mu_);
        rec.lsn = lsn_++;
        log_.push_back(rec);
        return rec.lsn;
    }
    std::vector<WalRecord> records_for(TxnId txn) const {
        std::vector<WalRecord> out;
        for (auto& r : log_)
            if (r.txn_id == txn) out.push_back(r);
        return out;
    }
    const std::vector<WalRecord>& all() const { return log_; }
};

// ---- Transaction context --------------------------------------------------

enum class TxnState { ACTIVE, COMMITTED, ABORTED };

struct Transaction {
    TxnId    id;
    TxnState state = TxnState::ACTIVE;
    std::chrono::steady_clock::time_point start_time;
};

// ---- Transaction Manager --------------------------------------------------

class TransactionManager {
    std::atomic<TxnId>   next_id_{1};
    std::mutex           txn_mu_;
    std::unordered_map<TxnId, Transaction> txns_;
    LockTable            lock_table_;
    WAL                  wal_;

public:
    TxnId begin() {
        TxnId id = next_id_++;
        std::lock_guard<std::mutex> lk(txn_mu_);
        txns_[id] = {id, TxnState::ACTIVE,
                     std::chrono::steady_clock::now()};
        return id;
    }

    void commit(TxnId id) {
        std::lock_guard<std::mutex> lk(txn_mu_);
        auto it = txns_.find(id);
        if (it == txns_.end()) throw std::runtime_error("Unknown txn");
        if (it->second.state != TxnState::ACTIVE)
            throw std::runtime_error("Txn not active");
        it->second.state = TxnState::COMMITTED;
        lock_table_.release_all(id);
    }

    void abort(TxnId id) {
        std::lock_guard<std::mutex> lk(txn_mu_);
        auto it = txns_.find(id);
        if (it == txns_.end()) return;
        it->second.state = TxnState::ABORTED;
        lock_table_.release_all(id);
    }

    // Called by storage engine to lock a row
    void lock_row(TxnId txn, const RowKey& key, LockMode mode) {
        lock_table_.acquire(txn, key, mode);
    }

    // Log a write operation (returns LSN)
    uint64_t log_write(TxnId txn, WalOp op,
                       const RowKey& key,
                       const std::string& old_val,
                       const std::string& new_val) {
        return wal_.append({txn, op, key, old_val, new_val, 0});
    }

    bool is_active(TxnId id) const {
        auto it = txns_.find(id);
        return it != txns_.end() && it->second.state == TxnState::ACTIVE;
    }

    const WAL& wal() const { return wal_; }
};

} // namespace memdb
