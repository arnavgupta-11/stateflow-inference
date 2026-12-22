// SPDX-License-Identifier: Apache-2.0
// Simulation configuration (JSON) and baseline policy presets.
#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "stateflow/cost_model.hpp"
#include "stateflow/json.hpp"
#include "stateflow/model_fingerprint.hpp"
#include "stateflow/policy.hpp"
#include "stateflow/scheduler.hpp"
#include "stateflow/storage_tier.hpp"

namespace stateflow {

class ConfigError : public std::runtime_error {
public:
    explicit ConfigError(std::vector<std::string> errors);
    [[nodiscard]] const std::vector<std::string>& errors() const { return errors_; }

private:
    std::vector<std::string> errors_;
};

struct WorkerSpec {
    std::string name;
    WorkerRole role = WorkerRole::Unified;
    std::size_t queue_capacity = 64;
};

struct WorkerFailureSpec {
    std::string worker;
    SimTimeUs at_us = 0;
    SimTimeUs recover_at_us = 0;  ///< 0 = never recovers
};

struct FaultSpec {
    double transfer_failure_probability = 0;   ///< tier write failures during moves/inserts
    double checksum_corruption_probability = 0;///< silent payload corruption on tier writes
    double p2p_failure_probability = 0;        ///< network failure per peer block pull
    double event_drop_probability = 0;         ///< index events lost in transit
    SimTimeUs reconcile_interval_us = 0;       ///< periodic index reconciliation (0 = off)
    std::vector<WorkerFailureSpec> worker_failures;
};

struct SimulationConfig {
    std::string name = "unnamed";
    uint64_t seed = 42;
    ModelFingerprint model;
    uint32_t block_tokens = 64;
    ComputeCostModel compute;
    NetworkModel network;
    std::vector<WorkerSpec> workers;
    std::vector<TierConfig> tiers;  ///< per-worker tier template (fastest first)
    SchedulerConfig scheduler;
    EvictionPolicyKind eviction = EvictionPolicyKind::LRU;
    EvictionParams eviction_params;
    bool cache_enabled = true;
    bool cache_responses = true;     ///< cache KV of generated tokens (multi-turn reuse)
    bool verify_checksums = true;
    bool allow_offload = true;
    uint64_t materialize_bytes = 4096;  ///< real bytes stored per block (capacity uses logical size)
    std::string data_dir;            ///< root for disk tiers ("" = system temp dir)
    bool keep_data = false;
    FaultSpec faults;
    json::Value workload;
    std::string journal_path;
    json::Value raw;                 ///< the configuration as given

    [[nodiscard]] uint64_t block_bytes() const { return model.kv_bytes_per_token() * block_tokens; }
    [[nodiscard]] TierCostTable tier_cost_table() const;

    /// Parse and validate; throws ConfigError listing every problem found.
    static SimulationConfig from_json(const json::Value& v);
};

/// Validate without throwing. Returns all errors (empty = valid).
std::vector<std::string> validate_config(const json::Value& v);

/// Apply a named baseline preset (or '+'-joined presets) to a config document.
/// Presets: no_cache, round_robin, least_queued, local_only, prefix, prefix_affinity,
/// affinity, adaptive, adaptive_no_p2p, p2p, never_restore, always_restore, hbm_only, tiered, lru, fifo, lfu,
/// ttl, cost_aware, prefix_aware.
json::Value apply_preset(const json::Value& config, const std::string& preset);
std::vector<std::string> known_presets();

}  // namespace stateflow
