// SPDX-License-Identifier: Apache-2.0
// Global, event-driven prefix-cache index: which workers and tiers hold which
// blocks. It is a *hint*: the per-worker CacheManager stays authoritative and
// every reuse is re-validated against it before execution.
#pragma once

#include <string>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "stateflow/cache_manager.hpp"
#include "stateflow/event.hpp"

namespace stateflow {

struct BlockLocation {
    WorkerId worker{0};
    TierId tier = TierId::HBM;
    bool available = true;     ///< false = tombstone (removed)
    bool transferring = false;
    uint64_t sequence = 0;     ///< sequence of the last applied event
};

struct WorkerPrefixMatch {
    WorkerId worker{0};
    std::size_t blocks = 0;
    uint64_t tokens = 0;
    std::vector<TierId> tiers;   ///< tier of each matched block, in chain order
    bool any_transferring = false;
};

struct PrefixQueryResult {
    std::size_t longest_blocks = 0;
    uint64_t longest_tokens = 0;
    /// Every worker with >= 1 matching block, longest match first.
    std::vector<WorkerPrefixMatch> workers;
    /// Blocks that exist in the index but under a different model fingerprint.
    std::size_t incompatible_blocks = 0;
    [[nodiscard]] const WorkerPrefixMatch* for_worker(WorkerId w) const {
        for (const auto& m : workers)
            if (m.worker == w) return &m;
        return nullptr;
    }
};

struct IndexStats {
    uint64_t events_applied = 0;
    uint64_t stale_dropped = 0;       ///< older sequence or generation
    uint64_t dead_worker_dropped = 0;
    uint64_t generation_resyncs = 0;  ///< newer generation seen without CACHE_RESET
    uint64_t reconciliations = 0;
    uint64_t reconcile_added = 0, reconcile_removed = 0, reconcile_changed = 0;
    uint64_t queries = 0;
};

struct ReconcileReport {
    uint64_t added = 0, removed = 0, changed = 0;
    [[nodiscard]] bool consistent() const { return added == 0 && removed == 0 && changed == 0; }
};

class PrefixCacheIndex {
public:
    /// Apply one cache event. Thread-safe; tolerates duplicates, reordering
    /// within a worker (via sequence numbers) and stale generations.
    void apply(const CacheEvent& e);

    [[nodiscard]] PrefixQueryResult query(std::span<const BlockHash> chain, const BlockHash& model_digest,
                                          uint32_t block_tokens) const;
    [[nodiscard]] std::vector<BlockLocation> locations(const BlockHash& h) const;
    [[nodiscard]] bool contains(const BlockHash& h) const;

    /// Replace the index's view of one worker with authoritative state.
    ReconcileReport reconcile(const CacheSnapshot& snap);
    /// Compare without modifying (consistency check).
    [[nodiscard]] ReconcileReport diff(const CacheSnapshot& snap) const;

    void clear();
    [[nodiscard]] IndexStats stats() const;
    [[nodiscard]] std::size_t size() const;          ///< blocks with >= 1 live location
    [[nodiscard]] bool worker_alive(WorkerId w) const;

private:
    struct Record {
        BlockHash parent;
        BlockHash model_digest;
        uint32_t token_count = 0;
        std::vector<BlockLocation> locs;
    };
    struct WorkerState {
        bool alive = true;
        uint64_t generation = 0;
        uint64_t last_sequence = 0;
    };

    void purge_worker_locked(WorkerId w);
    BlockLocation* loc_locked(Record& r, WorkerId w);
    [[nodiscard]] ReconcileReport diff_locked(const CacheSnapshot& snap) const;

    mutable std::mutex mu_;
    std::unordered_map<BlockHash, Record, BlockHashHasher> records_;
    std::unordered_map<WorkerId, WorkerState> workers_;
    mutable IndexStats stats_;
};

}  // namespace stateflow
