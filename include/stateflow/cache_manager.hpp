// SPDX-License-Identifier: Apache-2.0
// Per-worker KV-cache manager: authoritative owner of block metadata and of
// block placement across that worker's memory tiers.
//
// Thread-safety: every public method is safe to call concurrently. Tier I/O
// for an explicit move() runs outside the manager lock so unrelated lookups
// and inserts are not blocked; the block is marked Promoting/Demoting so it
// cannot be evicted, moved twice, or deleted underneath the transfer.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "stateflow/block.hpp"
#include "stateflow/event.hpp"
#include "stateflow/policy.hpp"
#include "stateflow/storage_tier.hpp"

namespace stateflow {

enum class CacheStatus : uint8_t {
    Ok,
    AlreadyPresent,
    NotFound,
    Busy,  ///< pinned or already transferring
    NoCapacity,
    SourceReadFailed,
    DestWriteFailed,
    ChecksumMismatch,  ///< destination copy failed validation (source kept)
    SourceCorrupt,     ///< the only copy failed validation and was discarded
    InvalidTier,
};
const char* to_string(CacheStatus s);

struct CacheManagerConfig {
    WorkerId worker{0};
    EvictionPolicyKind eviction = EvictionPolicyKind::LRU;
    EvictionParams eviction_params;
    bool verify_checksums = true;                  ///< validate on every read and after every write
    bool allow_offload = true;                     ///< demote to slower tiers instead of evicting
    double recompute_us_per_token = 50;            ///< used by cost-aware eviction scores
    double recompute_attn_us_per_token2 = 0.0004;  ///< attention term of the recompute estimate
};

struct BlockView {
    KVBlockMetadata meta;
    TierId tier = TierId::HBM;
    TierId target = TierId::HBM;
    BlockLifecycle state = BlockLifecycle::Created;
    uint32_t pins = 0;
    bool pending_delete = false;
    /// Readable from `tier` right now (resident, or source of an in-flight move).
    [[nodiscard]] bool available() const {
        return !pending_delete && (state == BlockLifecycle::Resident || state == BlockLifecycle::Promoting ||
                                   state == BlockLifecycle::Demoting);
    }
    [[nodiscard]] std::string state_string() const { return describe_state(state, tier, target); }
};

/// Cost and side effects of a cache operation.
struct OpReport {
    CacheStatus status = CacheStatus::Ok;
    TierId tier = TierId::HBM;  ///< final tier of the block
    uint32_t demotions = 0;     ///< cascaded demotions performed to make room
    uint32_t evictions = 0;     ///< blocks dropped entirely to make room
    uint64_t logical_bytes_moved = 0;
    double modeled_us = 0;     ///< modeled data-movement time (all moves)
    uint64_t measured_ns = 0;  ///< real wall-clock tier I/O time
};

struct CacheCounters {
    uint64_t inserts = 0, insert_failures = 0, duplicate_inserts = 0;
    uint64_t refreshes = 0;  ///< recomputed blocks placed in the fast tier, replacing a slower copy
    uint64_t lookups = 0, hits = 0;
    uint64_t promotions = 0, demotions = 0, evictions = 0, removals = 0, expirations = 0;
    uint64_t transfer_failures = 0, checksum_failures = 0;
    uint64_t bytes_promoted = 0, bytes_demoted = 0;  ///< logical bytes
    double modeled_transfer_us = 0;
    uint64_t measured_transfer_ns = 0;
};

struct TierUsage {
    TierId tier = TierId::HBM;
    std::string kind;
    bool modeled = true;
    uint64_t capacity_bytes = 0;
    uint64_t used_bytes = 0;
    std::size_t blocks = 0;
    TierStats io;
};

struct SnapshotEntry {
    BlockHash hash, parent, model_digest;
    TierId tier = TierId::HBM;
    uint32_t token_count = 0;
    bool available = true;
};

struct CacheSnapshot {
    WorkerId worker{0};
    uint64_t sequence = 0;  ///< last event sequence reflected in the snapshot
    uint64_t generation = 0;
    std::vector<SnapshotEntry> blocks;
};

class CacheManager {
public:
    CacheManager(CacheManagerConfig cfg, std::vector<std::unique_ptr<StorageTier>> tiers, EventSink* sink = nullptr);
    ~CacheManager();
    CacheManager(const CacheManager&) = delete;
    CacheManager& operator=(const CacheManager&) = delete;

    [[nodiscard]] WorkerId worker() const { return cfg_.worker; }
    [[nodiscard]] const CacheManagerConfig& config() const { return cfg_; }

    /// Store a new block. `meta.checksum` is computed here. Tries `preferred`
    /// first, falling back to slower tiers when the faster one cannot make room.
    OpReport insert(KVBlockMetadata meta, std::span<const std::byte> payload, SimTimeUs now,
                    TierId preferred = TierId::HBM);

    [[nodiscard]] std::optional<BlockView> lookup(const BlockHash& h) const;
    [[nodiscard]] bool contains_available(const BlockHash& h) const;
    /// Count of consecutive available blocks from the start of `chain` whose
    /// model digest matches. Records hits for the matched blocks.
    std::size_t longest_prefix(std::span<const BlockHash> chain, const BlockHash& model_digest);
    /// As above, without recording an access.
    [[nodiscard]] std::size_t peek_longest_prefix(std::span<const BlockHash> chain,
                                                  const BlockHash& model_digest) const;

    void touch(const BlockHash& h, SimTimeUs now);
    bool pin(const BlockHash& h);
    void unpin(const BlockHash& h);

    /// Move a block to `to` using the 8-step safe transfer protocol.
    OpReport move(const BlockHash& h, TierId to, SimTimeUs now);
    OpReport promote(const BlockHash& h, SimTimeUs now, TierId to = TierId::HBM) { return move(h, to, now); }

    /// Read and validate a payload (e.g. to serve a peer-to-peer pull).
    std::optional<std::vector<std::byte>> read_payload(const BlockHash& h, OpReport* report = nullptr);

    /// Delete a block. Busy blocks are marked and deleted when released.
    CacheStatus remove(const BlockHash& h);
    /// Deletion request for every block of a tenant. Returns blocks affected.
    std::size_t remove_tenant(const std::string& tenant_id);
    /// Remove idle unpinned blocks not accessed for `ttl_us`.
    std::size_t expire(SimTimeUs now, SimTimeUs ttl_us);
    /// Drop all state (e.g. worker crash). Emits CACHE_RESET.
    void reset(SimTimeUs now = 0);

    [[nodiscard]] CacheSnapshot snapshot() const;
    [[nodiscard]] CacheCounters counters() const;
    [[nodiscard]] std::vector<TierUsage> tier_usage() const;
    [[nodiscard]] std::size_t block_count() const;
    [[nodiscard]] bool has_tier(TierId t) const { return tiers_[tier_index(t)] != nullptr; }
    StorageTier* tier(TierId t) { return tiers_[tier_index(t)].get(); }
    [[nodiscard]] TierId fastest_tier() const;
    [[nodiscard]] std::optional<TierId> next_slower(TierId t) const;
    /// Modeled time to move `bytes` from tier `a` to tier `b`.
    [[nodiscard]] double modeled_move_us(TierId a, TierId b, uint64_t bytes) const;

    /// Internal invariant check used by tests: tier contents and accounting
    /// agree with metadata. Returns a list of violations (empty = consistent).
    [[nodiscard]] std::vector<std::string> check_invariants() const;

private:
    struct Entry {
        KVBlockMetadata meta;
        TierId tier = TierId::HBM;
        TierId target = TierId::HBM;
        BlockLifecycle state = BlockLifecycle::Created;
        uint32_t pins = 0;
        bool pending_delete = false;
    };

    bool make_room_locked(TierId t, uint64_t bytes, SimTimeUs now, OpReport& rep);
    CacheStatus move_locked(const BlockHash& h, TierId to, SimTimeUs now, OpReport& rep);
    void erase_locked(const BlockHash& h, bool count_eviction);
    void emit_locked(EventType type, const Entry* e, TierId tier, TierId source, SimTimeUs now);
    void flush_events();
    [[nodiscard]] uint64_t free_locked(TierId t) const;
    [[nodiscard]] VictimInfo victim_info_locked(const BlockHash& h) const;
    BlockView view_of(const Entry& e) const;

    CacheManagerConfig cfg_;
    std::array<std::unique_ptr<StorageTier>, kNumTiers> tiers_{};
    std::array<std::unique_ptr<EvictionPolicy>, kNumTiers> policies_{};
    std::array<uint64_t, kNumTiers> reserved_{};
    EventSink* sink_;

    mutable std::mutex mu_;
    std::unordered_map<BlockHash, Entry, BlockHashHasher> entries_;
    std::unordered_map<BlockHash, uint32_t, BlockHashHasher> children_;
    CacheCounters counters_;
    uint64_t sequence_ = 0;
    uint64_t generation_ = 0;
    std::vector<CacheEvent> pending_events_;
    std::mutex publish_mu_;  // preserves per-worker publish order
};

}  // namespace stateflow
