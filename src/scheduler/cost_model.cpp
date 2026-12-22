// SPDX-License-Identifier: Apache-2.0
#include "stateflow/cost_model.hpp"

#include <limits>
#include <cstdint>
#include <cstddef>
#include <algorithm>
#include <vector>
#include <optional>

namespace stateflow {

double ComputeCostModel::prefill_us(uint64_t new_tokens, uint64_t context_before) const {
    const double n = static_cast<double>(new_tokens);
    const double c = static_cast<double>(context_before);
    // Each new token attends to the existing context plus (on average) half of the new tokens.
    return n * prefill_us_per_token + prefill_attn_us_per_token2 * n * (c + n / 2.0);
}

double ComputeCostModel::decode_us(uint64_t output_tokens, uint64_t context) const {
    const double n = static_cast<double>(output_tokens);
    const double c = static_cast<double>(context);
    return n * decode_us_per_token + decode_attn_us_per_ctx_token * n * (c + n / 2.0);
}

ComputeCostModel ComputeCostModel::from_json(const json::Value& v) {
    ComputeCostModel m;
    m.prefill_us_per_token = v.get_double("prefill_us_per_token", m.prefill_us_per_token);
    m.prefill_attn_us_per_token2 = v.get_double("prefill_attn_us_per_token2", m.prefill_attn_us_per_token2);
    m.decode_us_per_token = v.get_double("decode_us_per_token", m.decode_us_per_token);
    m.decode_attn_us_per_ctx_token = v.get_double("decode_attn_us_per_ctx_token", m.decode_attn_us_per_ctx_token);
    m.cache_integration_us_per_block = v.get_double("cache_integration_us_per_block", m.cache_integration_us_per_block);
    m.scheduling_overhead_us = v.get_double("scheduling_overhead_us", m.scheduling_overhead_us);
    return m;
}

json::Value ComputeCostModel::to_json() const {
    json::Value v;
    v.set("prefill_us_per_token", prefill_us_per_token);
    v.set("prefill_attn_us_per_token2", prefill_attn_us_per_token2);
    v.set("decode_us_per_token", decode_us_per_token);
    v.set("decode_attn_us_per_ctx_token", decode_attn_us_per_ctx_token);
    v.set("cache_integration_us_per_block", cache_integration_us_per_block);
    v.set("scheduling_overhead_us", scheduling_overhead_us);
    return v;
}

NetworkModel NetworkModel::from_json(const json::Value& v) {
    NetworkModel n;
    n.p2p_enabled = v.get_bool("p2p_enabled", n.p2p_enabled);
    n.latency_us = v.get_double("latency_us", n.latency_us);
    n.bandwidth_bytes_per_s = v.get_double("bandwidth_bytes_per_second", n.bandwidth_bytes_per_s);
    return n;
}

json::Value NetworkModel::to_json() const {
    json::Value v;
    v.set("p2p_enabled", p2p_enabled);
    v.set("latency_us", latency_us);
    v.set("bandwidth_bytes_per_second", bandwidth_bytes_per_s);
    return v;
}

double TierCostTable::restore_us(TierId t, uint64_t bytes) const {
    std::size_t fastest = kNumTiers;
    for (std::size_t i = 0; i < kNumTiers; ++i)
        if (tiers[i]) {
            fastest = i;
            break;
        }
    if (tier_index(t) == fastest || !tiers[tier_index(t)]) return 0.0;
    const auto& src = *tiers[tier_index(t)];
    const auto& dst = *tiers[fastest];
    double bw = std::min(src.bandwidth_bytes_per_s, dst.bandwidth_bytes_per_s);
    return src.latency_us + dst.latency_us + (bw > 0 ? static_cast<double>(bytes) * 1e6 / bw : 0.0);
}

double TierCostTable::displacement_us(uint64_t bytes) const {
    std::size_t fastest = kNumTiers, next = kNumTiers;
    for (std::size_t i = 0; i < kNumTiers; ++i) {
        if (!tiers[i]) continue;
        if (fastest == kNumTiers) fastest = i;
        else if (next == kNumTiers) next = i;
    }
    if (next == kNumTiers) return 0.0;
    const auto& a = *tiers[fastest];
    const auto& b = *tiers[next];
    double bw = std::min(a.bandwidth_bytes_per_s, b.bandwidth_bytes_per_s);
    return a.latency_us + b.latency_us + (bw > 0 ? static_cast<double>(bytes) * 1e6 / bw : 0.0);
}

double displacement_cost_us(std::size_t entering_blocks, uint64_t block_bytes, uint64_t fast_free_bytes,
                            const TierCostTable& tiers) {
    const double need = static_cast<double>(entering_blocks) * static_cast<double>(block_bytes);
    const double free = static_cast<double>(fast_free_bytes);
    if (need <= free || block_bytes == 0) return 0.0;
    return (need - free) / static_cast<double>(block_bytes) * tiers.displacement_us(block_bytes);
}

ReusePlan plan_reuse(const std::vector<TierId>& block_tiers, uint64_t prompt_tokens, uint32_t block_tokens,
                     uint64_t block_bytes, const TierCostTable& tiers, const ComputeCostModel& compute,
                     double transfer_bias, uint64_t fast_free_bytes) {
    const std::size_t total_blocks = block_tokens ? static_cast<std::size_t>(prompt_tokens / block_tokens) : 0;
    ReusePlan best;
    best.prefill_us = compute.prefill_us(prompt_tokens, 0);
    best.displacement_us = displacement_cost_us(total_blocks, block_bytes, fast_free_bytes, tiers);
    double retrieval = 0;
    std::size_t resident = 0;  // reused blocks already in the fastest tier do not enter it again
    for (std::size_t k = 1; k <= block_tiers.size(); ++k) {
        const double restore = tiers.restore_us(block_tiers[k - 1], block_bytes);
        if (restore == 0.0) ++resident;
        retrieval += transfer_bias * restore + compute.cache_integration_us_per_block;
        const uint64_t reused = std::min<uint64_t>(prompt_tokens, k * static_cast<uint64_t>(block_tokens));
        const double prefill = compute.prefill_us(prompt_tokens - reused, reused);
        const double displace = displacement_cost_us(total_blocks - std::min(total_blocks, resident), block_bytes,
                                                     fast_free_bytes, tiers);
        if (retrieval + prefill + displace < best.total_us()) {
            best.blocks = k;
            best.retrieval_us = retrieval;
            best.prefill_us = prefill;
            best.displacement_us = displace;
        }
    }
    return best;
}

std::optional<uint64_t> restore_crossover_tokens(TierId tier, uint32_t block_tokens, uint64_t block_bytes,
                                                 const TierCostTable& tiers, const ComputeCostModel& compute,
                                                 uint64_t max_tokens) {
    const double per_block = tiers.restore_us(tier, block_bytes);
    // Compare restoring the whole prefix vs recomputing it, for prefixes of
    // n blocks (followed by a fixed 1-block suffix that is always computed).
    for (uint64_t n = 1; n * block_tokens <= max_tokens; ++n) {
        const uint64_t prefix = n * block_tokens;
        double restore = static_cast<double>(n) * (per_block + compute.cache_integration_us_per_block);
        double reuse_total = restore + compute.prefill_us(block_tokens, prefix);
        double recompute_total = compute.prefill_us(prefix + block_tokens, 0);
        if (reuse_total < recompute_total) return prefix;
    }
    return std::nullopt;
}

}  // namespace stateflow
