// SPDX-License-Identifier: Apache-2.0
// Request routing policies (Policies 1-5 of the specification).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "stateflow/cache_index.hpp"
#include "stateflow/cost_model.hpp"
#include "stateflow/request.hpp"

namespace stateflow {

enum class SchedulerPolicyKind : uint8_t { RoundRobin, LeastQueued, LongestPrefix, CacheAffinity, Adaptive };
const char* to_string(SchedulerPolicyKind k);
std::optional<SchedulerPolicyKind> scheduler_policy_from_string(std::string_view s);

enum class ReuseStrategy : uint8_t { Recompute, LocalReuse, PeerPull };
const char* to_string(ReuseStrategy s);

struct SchedulerConfig {
    SchedulerPolicyKind policy = SchedulerPolicyKind::Adaptive;
    bool consider_prefix_match = true;
    bool consider_queue_delay = true;
    bool consider_transfer_cost = true;
    bool allow_peer_pull = true;
    /// Cache affinity: score = matched_tokens - load_penalty_tokens * queue_length.
    double load_penalty_tokens = 512.0;
    /// Starvation guard: affinity is ignored for workers whose queue exceeds this.
    std::size_t affinity_max_queue = 16;
    /// Multiplier applied to transfer/restore estimates (sensitivity studies:
    /// 1.0 = accurate, 0.5 = underestimate by 2x, 2.0 = overestimate by 2x).
    double transfer_cost_bias = 1.0;
    /// Admission control: reject when the best worker's estimated queue delay
    /// exceeds the per-priority limit (0 = unlimited).
    bool admission_control = false;
    std::array<double, 3> max_queue_delay_us{0, 0, 0};
    /// Aging used by worker queues: one priority class per this much waiting.
    double priority_aging_us = 2'000'000.0;

    static SchedulerConfig from_json(const json::Value& v);
    [[nodiscard]] json::Value to_json() const;
};

/// Scheduler's view of one worker at decision time.
struct WorkerView {
    WorkerId id{0};
    WorkerRole role = WorkerRole::Unified;
    bool alive = true;
    std::size_t queue_length = 0;  ///< waiting + running
    std::size_t queue_capacity = 64;
    double est_queue_delay_us = 0;          ///< estimated wait before a new request starts
    double link_delay_us = 0;               ///< current network transfer queue at this worker
    uint64_t fast_free_bytes = UINT64_MAX;  ///< free space in the worker's fastest tier
};

struct SchedulingContext {
    const Request* request = nullptr;
    std::span<const BlockHash> chain;
    uint64_t prompt_tokens = 0;
    uint32_t block_tokens = 64;
    uint64_t block_bytes = 0;
    const PrefixQueryResult* prefix = nullptr;
    std::span<const WorkerView> workers;
    const TierCostTable* tier_costs = nullptr;
    const ComputeCostModel* compute = nullptr;
    const NetworkModel* network = nullptr;
    SimTimeUs now = 0;
};

struct Decision {
    bool admitted = true;
    WorkerId worker{0};
    ReuseStrategy strategy = ReuseStrategy::Recompute;
    std::size_t local_blocks = 0;  ///< planned reuse on the chosen worker
    std::size_t peer_blocks = 0;   ///< extra blocks pulled from `peer` (after local)
    WorkerId peer = kNoWorker;
    double est_queue_us = 0, est_retrieval_us = 0, est_prefill_us = 0, est_total_us = 0;
    std::string reason;
};

class Scheduler {
public:
    explicit Scheduler(SchedulerConfig cfg) : cfg_(std::move(cfg)) {}
    virtual ~Scheduler() = default;
    virtual Decision decide(const SchedulingContext& ctx) = 0;
    [[nodiscard]] const SchedulerConfig& config() const { return cfg_; }
    [[nodiscard]] virtual std::string name() const = 0;

protected:
    /// Workers that are alive and have queue space.
    [[nodiscard]] static std::vector<const WorkerView*> eligible(const SchedulingContext& ctx);
    /// Apply admission control to a provisional decision.
    void admit(const SchedulingContext& ctx, Decision& d) const;
    /// Fill estimate fields for a local-reuse decision on worker w.
    void estimate_local(const SchedulingContext& ctx, const WorkerView& w, Decision& d) const;
    SchedulerConfig cfg_;
};

std::unique_ptr<Scheduler> make_scheduler(const SchedulerConfig& cfg);

}  // namespace stateflow
