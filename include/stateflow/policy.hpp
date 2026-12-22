// SPDX-License-Identifier: Apache-2.0
// Eviction / demotion victim-selection policies. One instance tracks the
// blocks resident in one tier of one worker.
#pragma once

#include <list>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

#include "stateflow/types.hpp"

namespace stateflow {

enum class EvictionPolicyKind : uint8_t { LRU, FIFO, LFU, TTL, CostAware, PrefixAware };
const char* to_string(EvictionPolicyKind k);
std::optional<EvictionPolicyKind> eviction_policy_from_string(std::string_view s);

/// Inputs the score-based policies use. Provided on demand by the cache manager.
struct VictimInfo {
    uint64_t payload_bytes = 0;
    uint32_t token_count = 0;
    uint32_t depth = 0;               ///< position in its prefix chain
    uint32_t resident_children = 0;   ///< cached blocks whose parent is this block
    uint64_t access_count = 0;
    SimTimeUs created_at = 0;
    SimTimeUs last_accessed_at = 0;
    double recompute_cost_us = 0.0;   ///< estimated cost to regenerate the chain up to here
};

struct EvictionParams {
    SimTimeUs ttl_us = 0;                 ///< TTL policy: idle time before expiry
    double half_life_us = 30'000'000.0;   ///< cost-aware: recency decay half-life
};

class EvictionPolicy {
public:
    virtual ~EvictionPolicy() = default;
    virtual void on_insert(const BlockHash& h, SimTimeUs now) = 0;
    virtual void on_access(const BlockHash& h, SimTimeUs now) = 0;
    virtual void on_remove(const BlockHash& h) = 0;
    /// Choose a victim among tracked blocks for which `eligible` is true.
    virtual std::optional<BlockHash> choose_victim(const std::function<bool(const BlockHash&)>& eligible,
                                                   const std::function<VictimInfo(const BlockHash&)>& info,
                                                   SimTimeUs now) = 0;
    [[nodiscard]] virtual std::size_t size() const = 0;
    [[nodiscard]] virtual EvictionPolicyKind kind() const = 0;
};

std::unique_ptr<EvictionPolicy> make_eviction_policy(EvictionPolicyKind k, const EvictionParams& p = {});

/// Score used by the cost-aware policy (exposed for testing): higher = keep.
double cost_aware_score(const VictimInfo& v, SimTimeUs now, double half_life_us);
/// Score used by the prefix-aware policy (exposed for testing): higher = keep.
double prefix_aware_score(const VictimInfo& v, SimTimeUs now, double half_life_us);

}  // namespace stateflow
