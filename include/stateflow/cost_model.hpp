// SPDX-License-Identifier: Apache-2.0
// Configurable cost models. All values produced here are MODELED, never
// measured hardware performance (see docs/transfer_model.md).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "stateflow/json.hpp"
#include "stateflow/storage_tier.hpp"
#include "stateflow/types.hpp"

namespace stateflow {

struct ComputeCostModel {
    double prefill_us_per_token = 60.0;          ///< linear (MLP/projection) term
    double prefill_attn_us_per_token2 = 0.0004;  ///< quadratic attention term per (token x context)
    double decode_us_per_token = 200.0;          ///< amortized worker occupancy per output token (batched decode)
    double decode_attn_us_per_ctx_token = 0.0005;
    double cache_integration_us_per_block = 4.0;  ///< bookkeeping to attach a reused block
    double scheduling_overhead_us = 15.0;         ///< modeled router overhead per request

    /// Prefill time for `new_tokens` given `context_before` tokens already in the KV cache.
    [[nodiscard]] double prefill_us(uint64_t new_tokens, uint64_t context_before) const;
    [[nodiscard]] double decode_us(uint64_t output_tokens, uint64_t context) const;

    static ComputeCostModel from_json(const json::Value& v);
    [[nodiscard]] json::Value to_json() const;
};

struct NetworkModel {
    bool p2p_enabled = true;
    double latency_us = 25.0;
    double bandwidth_bytes_per_s = 12.5e9;  ///< 100 Gb/s
    [[nodiscard]] double transfer_us(uint64_t bytes) const {
        return latency_us + (bandwidth_bytes_per_s > 0 ? static_cast<double>(bytes) * 1e6 / bandwidth_bytes_per_s : 0);
    }
    static NetworkModel from_json(const json::Value& v);
    [[nodiscard]] json::Value to_json() const;
};

/// Modeled tier costs used by the scheduler when estimating restore time.
struct TierCostTable {
    std::array<std::optional<TierCostModel>, kNumTiers> tiers{};
    /// Time to bring `bytes` from `t` into the fastest tier (0 if already there).
    [[nodiscard]] double restore_us(TierId t, uint64_t bytes) const;
    /// Time to make room for `bytes` in a full fastest tier by demoting a block
    /// to the next slower tier (0 when there is no slower tier: eviction is free).
    [[nodiscard]] double displacement_us(uint64_t bytes) const;
};

/// Result of choosing how much of a cached prefix to reuse.
struct ReusePlan {
    std::size_t blocks = 0;      ///< reuse blocks [0, blocks)
    double retrieval_us = 0;     ///< modeled restore time for those blocks
    double prefill_us = 0;       ///< modeled prefill for the remaining tokens
    double displacement_us = 0;  ///< making room in a full fastest tier for every block that enters it
    [[nodiscard]] double total_us() const { return retrieval_us + prefill_us + displacement_us; }
};

/// Cost of making room for `entering_blocks` blocks of `block_bytes` in the
/// fastest tier when it has `fast_free_bytes` free. Restored, pulled and newly
/// computed blocks all enter the fastest tier, so this term is identical for
/// restoring or recomputing a block; it differs between workers.
double displacement_cost_us(std::size_t entering_blocks, uint64_t block_bytes, uint64_t fast_free_bytes,
                            const TierCostTable& tiers);

/// Choose the reuse length k <= tiers.size() minimizing retrieval + prefill.
/// A prefix must be contiguous, so a cheap block after an expensive one can
/// only be used if the expensive one is restored too.
/// `fast_free_bytes` is the free space in the fastest tier, used for the
/// (decision-neutral) displacement term of the plan.
ReusePlan plan_reuse(const std::vector<TierId>& block_tiers, uint64_t prompt_tokens, uint32_t block_tokens,
                     uint64_t block_bytes, const TierCostTable& tiers, const ComputeCostModel& compute,
                     double transfer_bias = 1.0, uint64_t fast_free_bytes = UINT64_MAX);

/// Smallest prefix (in tokens) for which restoring from `tier` beats recomputing it.
/// Returns nullopt if recomputation is always cheaper up to `max_tokens`.
/// Displacement is paid equally by restored and recomputed blocks, so it does
/// not move the crossover.
std::optional<uint64_t> restore_crossover_tokens(TierId tier, uint32_t block_tokens, uint64_t block_bytes,
                                                 const TierCostTable& tiers, const ComputeCostModel& compute,
                                                 uint64_t max_tokens = 1'000'000);

}  // namespace stateflow
