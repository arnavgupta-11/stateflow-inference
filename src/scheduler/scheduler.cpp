// SPDX-License-Identifier: Apache-2.0
#include "stateflow/scheduler.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace stateflow {

const char* to_string(SchedulerPolicyKind k) {
    switch (k) {
        case SchedulerPolicyKind::RoundRobin: return "round_robin";
        case SchedulerPolicyKind::LeastQueued: return "least_queued";
        case SchedulerPolicyKind::LongestPrefix: return "prefix";
        case SchedulerPolicyKind::CacheAffinity: return "affinity";
        case SchedulerPolicyKind::Adaptive: return "adaptive";
    }
    return "unknown";
}

std::optional<SchedulerPolicyKind> scheduler_policy_from_string(std::string_view s) {
    if (s == "round_robin" || s == "rr") return SchedulerPolicyKind::RoundRobin;
    if (s == "least_queued" || s == "least_queue" || s == "least_loaded") return SchedulerPolicyKind::LeastQueued;
    if (s == "prefix" || s == "longest_prefix" || s == "prefix_affinity") return SchedulerPolicyKind::LongestPrefix;
    if (s == "affinity" || s == "cache_affinity" || s == "affinity_load_penalty")
        return SchedulerPolicyKind::CacheAffinity;
    if (s == "adaptive" || s == "cost_aware") return SchedulerPolicyKind::Adaptive;
    return std::nullopt;
}

const char* to_string(ReuseStrategy s) {
    switch (s) {
        case ReuseStrategy::Recompute: return "recompute";
        case ReuseStrategy::LocalReuse: return "local_reuse";
        case ReuseStrategy::PeerPull: return "peer_pull";
    }
    return "unknown";
}

SchedulerConfig SchedulerConfig::from_json(const json::Value& v) {
    SchedulerConfig c;
    if (auto p = scheduler_policy_from_string(v.get_string("policy", "adaptive")))
        c.policy = *p;
    else
        throw std::runtime_error("scheduler.policy: unknown policy '" + v.get_string("policy") + "'");
    c.consider_prefix_match = v.get_bool("consider_prefix_match", c.consider_prefix_match);
    c.consider_queue_delay = v.get_bool("consider_queue_delay", c.consider_queue_delay);
    c.consider_transfer_cost = v.get_bool("consider_transfer_cost", c.consider_transfer_cost);
    c.allow_peer_pull = v.get_bool("allow_peer_pull", c.allow_peer_pull);
    c.load_penalty_tokens = v.get_double("load_penalty_tokens", c.load_penalty_tokens);
    c.affinity_max_queue =
        static_cast<std::size_t>(v.get_int("affinity_max_queue", static_cast<int64_t>(c.affinity_max_queue)));
    c.transfer_cost_bias = v.get_double("transfer_cost_bias", c.transfer_cost_bias);
    c.admission_control = v.get_bool("admission_control", c.admission_control);
    if (const auto* m = v.find("max_queue_delay_us")) {
        c.max_queue_delay_us[0] = m->get_double("interactive", 0);
        c.max_queue_delay_us[1] = m->get_double("agent", 0);
        c.max_queue_delay_us[2] = m->get_double("batch", 0);
    }
    c.priority_aging_us = v.get_double("priority_aging_us", c.priority_aging_us);
    return c;
}

json::Value SchedulerConfig::to_json() const {
    json::Value v;
    v.set("policy", to_string(policy));
    v.set("consider_prefix_match", consider_prefix_match);
    v.set("consider_queue_delay", consider_queue_delay);
    v.set("consider_transfer_cost", consider_transfer_cost);
    v.set("allow_peer_pull", allow_peer_pull);
    v.set("load_penalty_tokens", load_penalty_tokens);
    v.set("affinity_max_queue", affinity_max_queue);
    v.set("transfer_cost_bias", transfer_cost_bias);
    v.set("admission_control", admission_control);
    json::Value m;
    m.set("interactive", max_queue_delay_us[0]);
    m.set("agent", max_queue_delay_us[1]);
    m.set("batch", max_queue_delay_us[2]);
    v.set("max_queue_delay_us", std::move(m));
    v.set("priority_aging_us", priority_aging_us);
    return v;
}

std::vector<const WorkerView*> Scheduler::eligible(const SchedulingContext& ctx) {
    std::vector<const WorkerView*> out;
    for (const auto& w : ctx.workers)
        if (w.alive && w.role != WorkerRole::Decode && w.queue_length < w.queue_capacity) out.push_back(&w);
    return out;
}

void Scheduler::admit(const SchedulingContext& ctx, Decision& d) const {
    if (!d.admitted || !cfg_.admission_control) return;
    double limit = cfg_.max_queue_delay_us[static_cast<std::size_t>(ctx.request->priority)];
    if (limit > 0 && d.est_queue_us > limit) {
        d.admitted = false;
        d.reason = "admission_control: estimated queue delay exceeds limit";
    }
}

void Scheduler::estimate_local(const SchedulingContext& ctx, const WorkerView& w, Decision& d) const {
    d.worker = w.id;
    d.est_queue_us = w.est_queue_delay_us;
    const WorkerPrefixMatch* m = ctx.prefix ? ctx.prefix->for_worker(w.id) : nullptr;
    std::vector<TierId> tiers = m ? m->tiers : std::vector<TierId>{};
    d.local_blocks = tiers.size();
    double retrieval = 0;
    for (auto t : tiers)
        retrieval += ctx.tier_costs->restore_us(t, ctx.block_bytes) + ctx.compute->cache_integration_us_per_block;
    const uint64_t reused =
        std::min<uint64_t>(ctx.prompt_tokens, d.local_blocks * static_cast<uint64_t>(ctx.block_tokens));
    d.est_retrieval_us = retrieval;
    d.est_prefill_us = ctx.compute->prefill_us(ctx.prompt_tokens - reused, reused);
    d.est_total_us = d.est_queue_us + d.est_retrieval_us + d.est_prefill_us;
    d.strategy = d.local_blocks > 0 ? ReuseStrategy::LocalReuse : ReuseStrategy::Recompute;
}

namespace {

std::size_t match_blocks(const SchedulingContext& ctx, WorkerId w) {
    if (!ctx.prefix) return 0;
    const auto* m = ctx.prefix->for_worker(w);
    return m ? m->blocks : 0;
}

Decision reject(const char* why) {
    Decision d;
    d.admitted = false;
    d.reason = why;
    return d;
}

class RoundRobinScheduler final : public Scheduler {
public:
    using Scheduler::Scheduler;
    Decision decide(const SchedulingContext& ctx) override {
        auto el = eligible(ctx);
        if (el.empty()) return reject("no eligible worker");
        const WorkerView* w = el[next_++ % el.size()];
        Decision d;
        estimate_local(ctx, *w, d);
        d.reason = "round robin";
        admit(ctx, d);
        return d;
    }
    [[nodiscard]] std::string name() const override { return "round_robin"; }

private:
    uint64_t next_ = 0;
};

class LeastQueuedScheduler final : public Scheduler {
public:
    using Scheduler::Scheduler;
    Decision decide(const SchedulingContext& ctx) override {
        auto el = eligible(ctx);
        if (el.empty()) return reject("no eligible worker");
        const WorkerView* best = *std::min_element(el.begin(), el.end(), [](const auto* a, const auto* b) {
            if (a->queue_length != b->queue_length) return a->queue_length < b->queue_length;
            if (a->est_queue_delay_us != b->est_queue_delay_us) return a->est_queue_delay_us < b->est_queue_delay_us;
            return a->id < b->id;
        });
        Decision d;
        estimate_local(ctx, *best, d);
        d.reason = "least queued";
        admit(ctx, d);
        return d;
    }
    [[nodiscard]] std::string name() const override { return "least_queued"; }
};

class LongestPrefixScheduler final : public Scheduler {
public:
    using Scheduler::Scheduler;
    Decision decide(const SchedulingContext& ctx) override {
        auto el = eligible(ctx);
        if (el.empty()) return reject("no eligible worker");
        const WorkerView* best = *std::min_element(el.begin(), el.end(), [&](const auto* a, const auto* b) {
            std::size_t ma = match_blocks(ctx, a->id), mb = match_blocks(ctx, b->id);
            if (ma != mb) return ma > mb;
            if (a->queue_length != b->queue_length) return a->queue_length < b->queue_length;
            return a->id < b->id;
        });
        Decision d;
        estimate_local(ctx, *best, d);
        d.reason = d.local_blocks ? "longest prefix match" : "no prefix match: least queued";
        admit(ctx, d);
        return d;
    }
    [[nodiscard]] std::string name() const override { return "prefix"; }
};

class CacheAffinityScheduler final : public Scheduler {
public:
    using Scheduler::Scheduler;
    Decision decide(const SchedulingContext& ctx) override {
        auto el = eligible(ctx);
        if (el.empty()) return reject("no eligible worker");
        auto score = [&](const WorkerView* w) {
            double matched = static_cast<double>(match_blocks(ctx, w->id)) * ctx.block_tokens;
            if (w->queue_length > cfg_.affinity_max_queue) matched = 0;  // starvation guard
            return matched - cfg_.load_penalty_tokens * static_cast<double>(w->queue_length);
        };
        const WorkerView* best = *std::min_element(el.begin(), el.end(), [&](const auto* a, const auto* b) {
            double sa = score(a), sb = score(b);
            if (sa != sb) return sa > sb;
            return a->id < b->id;
        });
        Decision d;
        estimate_local(ctx, *best, d);
        d.reason = "cache affinity with load penalty";
        admit(ctx, d);
        return d;
    }
    [[nodiscard]] std::string name() const override { return "affinity"; }
};

/// Choose the best contiguous reuse length from per-block retrieval costs.
struct PrefixChoice {
    std::size_t blocks = 0;
    double retrieval_us = 0;
    double prefill_us = 0;
};

PrefixChoice best_prefix(const std::vector<double>& block_costs, uint64_t prompt_tokens, uint32_t block_tokens,
                         const ComputeCostModel& compute, double fixed_cost_if_used = 0, std::size_t fixed_from = 0) {
    PrefixChoice best;
    best.prefill_us = compute.prefill_us(prompt_tokens, 0);
    double acc = 0;
    for (std::size_t k = 1; k <= block_costs.size(); ++k) {
        acc += block_costs[k - 1];
        double fixed = (k > fixed_from) ? fixed_cost_if_used : 0.0;
        uint64_t reused = std::min<uint64_t>(prompt_tokens, k * static_cast<uint64_t>(block_tokens));
        double prefill = compute.prefill_us(prompt_tokens - reused, reused);
        if (acc + fixed + prefill < best.retrieval_us + best.prefill_us) {
            best.blocks = k;
            best.retrieval_us = acc + fixed;
            best.prefill_us = prefill;
        }
    }
    return best;
}

class AdaptiveScheduler final : public Scheduler {
public:
    using Scheduler::Scheduler;

    Decision decide(const SchedulingContext& ctx) override {
        auto el = eligible(ctx);
        if (el.empty()) return reject("no eligible worker");
        const double bias = cfg_.transfer_cost_bias;
        Decision best;
        best.admitted = false;
        double best_total = std::numeric_limits<double>::infinity();

        for (const WorkerView* w : el) {
            const double queue = cfg_.consider_queue_delay ? w->est_queue_delay_us : 0.0;
            std::vector<TierId> local_tiers;
            if (cfg_.consider_prefix_match && ctx.prefix)
                if (const auto* m = ctx.prefix->for_worker(w->id)) local_tiers = m->tiers;

            std::vector<double> costs;
            costs.reserve(ctx.chain.size());
            for (auto t : local_tiers)
                costs.push_back(cost_of(ctx, bias * ctx.tier_costs->restore_us(t, ctx.block_bytes)));
            // Every block that enters the fastest tier (restored, pulled or newly
            // computed) must find room there; only reused blocks already resident
            // avoid it. This term separates workers, not reuse strategies.
            const std::size_t total_blocks =
                ctx.block_tokens ? static_cast<std::size_t>(ctx.prompt_tokens / ctx.block_tokens) : 0;
            auto displacement = [&](std::size_t reused_blocks) {
                std::size_t resident = 0;
                for (std::size_t i = 0; i < std::min(reused_blocks, local_tiers.size()); ++i)
                    resident += ctx.tier_costs->restore_us(local_tiers[i], ctx.block_bytes) == 0.0;
                return displacement_cost_us(total_blocks - std::min(total_blocks, resident), ctx.block_bytes,
                                            w->fast_free_bytes, *ctx.tier_costs);
            };

            PrefixChoice local = choose(ctx, costs, 0, 0);
            Decision cand;
            cand.worker = w->id;
            cand.local_blocks = local.blocks;
            cand.strategy = local.blocks ? ReuseStrategy::LocalReuse : ReuseStrategy::Recompute;
            cand.est_queue_us = queue;
            cand.est_retrieval_us = local.retrieval_us + displacement(local.blocks);
            cand.est_prefill_us = local.prefill_us;
            cand.est_total_us = queue + cand.est_retrieval_us + local.prefill_us;

            // Peer-to-peer option: keep the local prefix and pull the rest from a peer.
            if (cfg_.allow_peer_pull && ctx.network && ctx.network->p2p_enabled && cfg_.consider_prefix_match &&
                ctx.prefix) {
                for (const auto& pm : ctx.prefix->workers) {
                    if (pm.worker == w->id || pm.blocks <= local_tiers.size()) continue;
                    const WorkerView* src = find(ctx, pm.worker);
                    if (!src || !src->alive) continue;
                    std::vector<double> pc = costs;
                    for (std::size_t i = local_tiers.size(); i < pm.blocks; ++i) {
                        double read = ctx.tier_costs->restore_us(pm.tiers[i], ctx.block_bytes);
                        double net = ctx.network->transfer_us(ctx.block_bytes) - ctx.network->latency_us;
                        pc.push_back(cost_of(ctx, bias * (read + net)));
                    }
                    double fixed = bias * ctx.network->latency_us + std::max(w->link_delay_us, src->link_delay_us);
                    PrefixChoice peer = choose(ctx, pc, fixed, local_tiers.size());
                    peer.retrieval_us += displacement(local_tiers.size());
                    double total = queue + peer.retrieval_us + peer.prefill_us;
                    if (peer.blocks > local_tiers.size() && total < cand.est_total_us) {
                        cand.strategy = ReuseStrategy::PeerPull;
                        cand.local_blocks = local_tiers.size();
                        cand.peer_blocks = peer.blocks - local_tiers.size();
                        cand.peer = pm.worker;
                        cand.est_retrieval_us = peer.retrieval_us;
                        cand.est_prefill_us = peer.prefill_us;
                        cand.est_total_us = total;
                    }
                }
            }
            if (cand.est_total_us < best_total ||
                (cand.est_total_us == best_total &&
                 (cand.est_queue_us < best.est_queue_us ||
                  (cand.est_queue_us == best.est_queue_us && cand.worker < best.worker)))) {
                best = cand;
                best.admitted = true;
                best_total = cand.est_total_us;
            }
        }
        best.reason = std::string("adaptive: min(queue + retrieval + prefill) via ") + to_string(best.strategy);
        admit(ctx, best);
        return best;
    }
    [[nodiscard]] std::string name() const override { return "adaptive"; }

private:
    [[nodiscard]] double cost_of(const SchedulingContext& ctx, double transfer_us) const {
        return transfer_us + ctx.compute->cache_integration_us_per_block;
    }
    [[nodiscard]] PrefixChoice choose(const SchedulingContext& ctx, const std::vector<double>& costs, double fixed,
                                      std::size_t fixed_from) const {
        if (!cfg_.consider_transfer_cost) {
            // Reuse everything that is cached, regardless of where it lives.
            PrefixChoice c;
            c.blocks = costs.size();
            for (double x : costs) c.retrieval_us += x;
            if (c.blocks > fixed_from) c.retrieval_us += fixed;
            uint64_t reused = std::min<uint64_t>(ctx.prompt_tokens, c.blocks * static_cast<uint64_t>(ctx.block_tokens));
            c.prefill_us = ctx.compute->prefill_us(ctx.prompt_tokens - reused, reused);
            return c;
        }
        return best_prefix(costs, ctx.prompt_tokens, ctx.block_tokens, *ctx.compute, fixed, fixed_from);
    }
    static const WorkerView* find(const SchedulingContext& ctx, WorkerId id) {
        for (const auto& w : ctx.workers)
            if (w.id == id) return &w;
        return nullptr;
    }
};

}  // namespace

std::unique_ptr<Scheduler> make_scheduler(const SchedulerConfig& cfg) {
    switch (cfg.policy) {
        case SchedulerPolicyKind::RoundRobin: return std::make_unique<RoundRobinScheduler>(cfg);
        case SchedulerPolicyKind::LeastQueued: return std::make_unique<LeastQueuedScheduler>(cfg);
        case SchedulerPolicyKind::LongestPrefix: return std::make_unique<LongestPrefixScheduler>(cfg);
        case SchedulerPolicyKind::CacheAffinity: return std::make_unique<CacheAffinityScheduler>(cfg);
        case SchedulerPolicyKind::Adaptive: return std::make_unique<AdaptiveScheduler>(cfg);
    }
    return std::make_unique<AdaptiveScheduler>(cfg);
}

}  // namespace stateflow
