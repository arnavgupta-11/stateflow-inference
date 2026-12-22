// SPDX-License-Identifier: Apache-2.0
#include <cstdint>
#include <cstddef>
#include <algorithm>
#include <gtest/gtest.h>
#include <vector>

#include "stateflow/scheduler.hpp"

using namespace stateflow;

namespace {

struct Fixture {
    Request req;
    std::vector<BlockHash> chain;
    PrefixQueryResult prefix;
    std::vector<WorkerView> workers;
    TierCostTable tiers;
    ComputeCostModel compute;
    NetworkModel net;

    Fixture() {
        req.prompt = {Segment{1, 64 * 32, {}}};
        for (uint64_t i = 0; i < 32; ++i) chain.push_back(BlockHash{1, i + 1});
        for (uint32_t i = 0; i < 3; ++i) {
            WorkerView w;
            w.id = WorkerId(i);
            workers.push_back(w);
        }
        tiers.tiers[0] = TierCostModel{1, 1e12};
        tiers.tiers[1] = TierCostModel{10, 25e9};
        tiers.tiers[2] = TierCostModel{80, 3e9};
    }
    void give(uint32_t worker, std::size_t blocks, TierId tier = TierId::HBM) {
        WorkerPrefixMatch m;
        m.worker = WorkerId(worker);
        m.blocks = blocks;
        m.tokens = blocks * 64;
        m.tiers.assign(blocks, tier);
        prefix.workers.push_back(m);
        std::sort(prefix.workers.begin(), prefix.workers.end(), [](auto& a, auto& b) { return a.blocks > b.blocks; });
        prefix.longest_blocks = prefix.workers.front().blocks;
    }
    SchedulingContext ctx() {
        SchedulingContext c;
        c.request = &req;
        c.chain = chain;
        c.prompt_tokens = req.prompt_tokens();
        c.block_tokens = 64;
        c.block_bytes = 8 << 20;
        c.prefix = &prefix;
        c.workers = workers;
        c.tier_costs = &tiers;
        c.compute = &compute;
        c.network = &net;
        return c;
    }
};

Decision run(SchedulerPolicyKind k, Fixture& f, SchedulerConfig cfg = {}) {
    cfg.policy = k;
    auto s = make_scheduler(cfg);
    return s->decide(f.ctx());
}

}  // namespace

TEST(Scheduler, RoundRobinCycles) {
    Fixture f;
    SchedulerConfig cfg;
    cfg.policy = SchedulerPolicyKind::RoundRobin;
    auto s = make_scheduler(cfg);
    EXPECT_EQ(s->decide(f.ctx()).worker, WorkerId(0));
    EXPECT_EQ(s->decide(f.ctx()).worker, WorkerId(1));
    EXPECT_EQ(s->decide(f.ctx()).worker, WorkerId(2));
    EXPECT_EQ(s->decide(f.ctx()).worker, WorkerId(0));
}

TEST(Scheduler, RoundRobinSkipsDeadWorkers) {
    Fixture f;
    f.workers[1].alive = false;
    SchedulerConfig cfg;
    cfg.policy = SchedulerPolicyKind::RoundRobin;
    auto s = make_scheduler(cfg);
    for (int i = 0; i < 6; ++i) EXPECT_NE(s->decide(f.ctx()).worker, WorkerId(1));
}

TEST(Scheduler, LeastQueuedPicksShortestQueue) {
    Fixture f;
    f.workers[0].queue_length = 5;
    f.workers[1].queue_length = 1;
    f.workers[2].queue_length = 3;
    EXPECT_EQ(run(SchedulerPolicyKind::LeastQueued, f).worker, WorkerId(1));
}

TEST(Scheduler, LongestPrefixPrefersCacheOwner) {
    Fixture f;
    f.give(2, 20);
    f.give(0, 5);
    f.workers[2].queue_length = 10;
    auto d = run(SchedulerPolicyKind::LongestPrefix, f);
    EXPECT_EQ(d.worker, WorkerId(2));
    EXPECT_EQ(d.local_blocks, 20u);
    EXPECT_EQ(d.strategy, ReuseStrategy::LocalReuse);
}

TEST(Scheduler, LongestPrefixWithoutMatchFallsBackToLeastQueued) {
    Fixture f;
    f.workers[0].queue_length = 4;
    f.workers[1].queue_length = 0;
    f.workers[2].queue_length = 2;
    auto d = run(SchedulerPolicyKind::LongestPrefix, f);
    EXPECT_EQ(d.worker, WorkerId(1));
    EXPECT_EQ(d.strategy, ReuseStrategy::Recompute);
}

TEST(Scheduler, AffinityLoadPenaltyAvoidsHotspot) {
    Fixture f;
    f.give(0, 8);  // 512 tokens cached on worker 0
    f.workers[0].queue_length = 3;
    SchedulerConfig cfg;
    cfg.load_penalty_tokens = 512;  // 3 queued -> -1536 + 512 < 0 for idle workers
    EXPECT_EQ(run(SchedulerPolicyKind::CacheAffinity, f, cfg).worker, WorkerId(1));
    f.workers[0].queue_length = 0;
    EXPECT_EQ(run(SchedulerPolicyKind::CacheAffinity, f, cfg).worker, WorkerId(0));
}

TEST(Scheduler, AffinityStarvationGuardIgnoresOverloadedOwner) {
    Fixture f;
    f.give(0, 32);
    f.workers[0].queue_length = 20;
    SchedulerConfig cfg;
    cfg.load_penalty_tokens = 1;  // tiny penalty would otherwise keep piling on
    cfg.affinity_max_queue = 16;
    EXPECT_NE(run(SchedulerPolicyKind::CacheAffinity, f, cfg).worker, WorkerId(0));
}

TEST(Scheduler, AdaptivePrefersCacheHitWhenOwnerIsIdle) {
    Fixture f;
    f.give(1, 32);
    auto d = run(SchedulerPolicyKind::Adaptive, f);
    EXPECT_EQ(d.worker, WorkerId(1));
    EXPECT_EQ(d.strategy, ReuseStrategy::LocalReuse);
    EXPECT_EQ(d.local_blocks, 32u);
    EXPECT_LT(d.est_total_us, f.compute.prefill_us(64 * 32, 0));
}

TEST(Scheduler, AdaptiveAvoidsBusyCacheOwner) {
    Fixture f;
    f.give(1, 32);
    f.workers[1].est_queue_delay_us = 10e6;  // 10 s backlog
    f.workers[1].queue_length = 30;
    SchedulerConfig cfg;
    cfg.allow_peer_pull = false;
    auto d = run(SchedulerPolicyKind::Adaptive, f, cfg);
    EXPECT_NE(d.worker, WorkerId(1));
    EXPECT_EQ(d.strategy, ReuseStrategy::Recompute);
}

TEST(Scheduler, AdaptivePullsFromBusyOwnerOverNetwork) {
    Fixture f;
    f.give(1, 32);
    f.workers[1].est_queue_delay_us = 10e6;
    auto d = run(SchedulerPolicyKind::Adaptive, f);
    EXPECT_NE(d.worker, WorkerId(1));
    EXPECT_EQ(d.strategy, ReuseStrategy::PeerPull);
    EXPECT_EQ(d.peer, WorkerId(1));
    EXPECT_GT(d.peer_blocks, 0u);
}

TEST(Scheduler, AdaptiveRecomputesWhenRestoreIsTooSlow) {
    Fixture f;
    f.tiers.tiers[2] = TierCostModel{80, 1e6};  // absurdly slow disk: 8 s per block
    f.give(0, 32, TierId::Disk);
    auto d = run(SchedulerPolicyKind::Adaptive, f);
    EXPECT_EQ(d.local_blocks, 0u);
    EXPECT_EQ(d.strategy, ReuseStrategy::Recompute);
}

TEST(Scheduler, TransferBiasChangesDecision) {
    Fixture f;
    f.give(0, 32, TierId::Disk);
    SchedulerConfig cfg;
    cfg.allow_peer_pull = false;
    auto accurate = run(SchedulerPolicyKind::Adaptive, f, cfg);
    cfg.transfer_cost_bias = 1000.0;  // grossly overestimated transfer cost
    auto pessimistic = run(SchedulerPolicyKind::Adaptive, f, cfg);
    EXPECT_GT(accurate.local_blocks, pessimistic.local_blocks);
}

TEST(Scheduler, AdmissionControlRejectsOverloadedBatch) {
    Fixture f;
    for (auto& w : f.workers) w.est_queue_delay_us = 5e6;
    f.req.priority = Priority::Batch;
    SchedulerConfig cfg;
    cfg.admission_control = true;
    cfg.max_queue_delay_us = {0, 0, 1e6};
    EXPECT_FALSE(run(SchedulerPolicyKind::LeastQueued, f, cfg).admitted);
    f.req.priority = Priority::Interactive;  // no limit for interactive
    EXPECT_TRUE(run(SchedulerPolicyKind::LeastQueued, f, cfg).admitted);
}

TEST(Scheduler, FullQueuesAndDecodeWorkersAreIneligible) {
    Fixture f;
    f.workers[0].queue_length = f.workers[0].queue_capacity;
    f.workers[1].role = WorkerRole::Decode;
    for (auto k : {SchedulerPolicyKind::RoundRobin, SchedulerPolicyKind::LeastQueued,
                   SchedulerPolicyKind::LongestPrefix, SchedulerPolicyKind::CacheAffinity,
                   SchedulerPolicyKind::Adaptive})
        EXPECT_EQ(run(k, f).worker, WorkerId(2));
    f.workers[2].alive = false;
    EXPECT_FALSE(run(SchedulerPolicyKind::Adaptive, f).admitted);
}

TEST(Scheduler, PolicyNames) {
    for (auto k : {SchedulerPolicyKind::RoundRobin, SchedulerPolicyKind::LeastQueued,
                   SchedulerPolicyKind::LongestPrefix, SchedulerPolicyKind::CacheAffinity,
                   SchedulerPolicyKind::Adaptive})
        EXPECT_EQ(*scheduler_policy_from_string(to_string(k)), k);
    EXPECT_FALSE(scheduler_policy_from_string("magic").has_value());
}
