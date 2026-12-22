// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "stateflow/cost_model.hpp"

using namespace stateflow;

namespace {
TierCostTable table(double disk_bw = 3e9) {
    TierCostTable t;
    t.tiers[0] = TierCostModel{1, 1e12};
    t.tiers[1] = TierCostModel{10, 25e9};
    t.tiers[2] = TierCostModel{80, disk_bw};
    return t;
}
}  // namespace

TEST(CostModel, PrefillLinearPlusQuadratic) {
    ComputeCostModel m;
    m.prefill_us_per_token = 10;
    m.prefill_attn_us_per_token2 = 0.001;
    EXPECT_DOUBLE_EQ(m.prefill_us(100, 0), 1000 + 0.001 * 100 * 50);
    // Context makes the same new tokens more expensive.
    EXPECT_GT(m.prefill_us(100, 10000), m.prefill_us(100, 0));
    EXPECT_DOUBLE_EQ(m.prefill_us(0, 5000), 0.0);
}

TEST(CostModel, RestoreFromFastestTierIsFree) {
    auto t = table();
    EXPECT_DOUBLE_EQ(t.restore_us(TierId::HBM, 1 << 20), 0.0);
    double host = t.restore_us(TierId::Host, 25'000'000);
    EXPECT_NEAR(host, 10 + 1 + 1000.0, 1e-6);  // latency(src)+latency(dst)+bytes/bw
    EXPECT_GT(t.restore_us(TierId::Disk, 1 << 20), t.restore_us(TierId::Host, 1 << 20));
}

TEST(CostModel, PlanReuseTakesEverythingWhenCheap) {
    ComputeCostModel m;
    auto t = table();
    std::vector<TierId> tiers(10, TierId::Host);
    auto p = plan_reuse(tiers, 64 * 12, 64, 8 << 20, t, m);
    EXPECT_EQ(p.blocks, 10u);
    EXPECT_LT(p.total_us(), m.prefill_us(64 * 12, 0));
}

TEST(CostModel, PlanReuseStopsBeforeSlowTier) {
    ComputeCostModel m;
    auto t = table(1e6);  // 1 MB/s disk: hopeless
    std::vector<TierId> tiers = {TierId::HBM, TierId::HBM, TierId::Disk, TierId::Disk};
    auto p = plan_reuse(tiers, 64 * 6, 64, 8 << 20, t, m);
    EXPECT_EQ(p.blocks, 2u);
}

TEST(CostModel, CrossoverExistsAndMovesWithBandwidth) {
    ComputeCostModel m;
    m.prefill_us_per_token = 20;
    m.prefill_attn_us_per_token2 = 0.002;
    const uint64_t bytes = 8 << 20;
    // Host: restore per block (~337 us) < recompute per block (1280+ us): reuse wins immediately.
    auto host = restore_crossover_tokens(TierId::Host, 64, bytes, table(), m);
    ASSERT_TRUE(host.has_value());
    EXPECT_EQ(*host, 64u);
    // Slow disk: per-block restore exceeds linear prefill, but quadratic attention
    // makes long prefixes expensive to recompute, so a crossover appears later.
    auto slow = restore_crossover_tokens(TierId::Disk, 64, bytes, table(2e9 / 4), m);
    ASSERT_TRUE(slow.has_value());
    EXPECT_GT(*slow, 64u);
    auto slower = restore_crossover_tokens(TierId::Disk, 64, bytes, table(2e9 / 8), m);
    ASSERT_TRUE(slower.has_value());
    EXPECT_GT(*slower, *slow);
    // Without the attention term there is no crossover for a too-slow tier.
    m.prefill_attn_us_per_token2 = 0;
    EXPECT_FALSE(restore_crossover_tokens(TierId::Disk, 64, bytes, table(1e8), m, 100000).has_value());
}

TEST(CostModel, NetworkTransfer) {
    NetworkModel n;
    n.latency_us = 20;
    n.bandwidth_bytes_per_s = 1e10;
    EXPECT_DOUBLE_EQ(n.transfer_us(10'000'000), 20 + 1000);
    auto back = NetworkModel::from_json(n.to_json());
    EXPECT_DOUBLE_EQ(back.bandwidth_bytes_per_s, n.bandwidth_bytes_per_s);
}

TEST(CostModel, DisplacementIsSymmetricBetweenRestoreAndRecompute) {
    auto t = table(3e9);
    // HBM -> next slower tier present (host here).
    EXPECT_NEAR(t.displacement_us(25'000'000), 1 + 10 + 1000.0, 1e-6);
    TierCostTable only_hbm;
    only_hbm.tiers[0] = TierCostModel{1, 1e12};
    EXPECT_DOUBLE_EQ(only_hbm.displacement_us(1 << 20), 0.0);       // eviction is free
    EXPECT_DOUBLE_EQ(displacement_cost_us(10, 100, 1000, t), 0.0);  // fits in free space
    EXPECT_NEAR(displacement_cost_us(10, 100, 500, t), 5 * t.displacement_us(100), 1e-9);

    // Restored and recomputed blocks both enter a full HBM, so a full HBM
    // raises the cost of the plan but does not change how much is reused.
    TierCostTable ssd;
    ssd.tiers[0] = TierCostModel{1, 1e12};
    ssd.tiers[2] = TierCostModel{80, 4e9};
    ComputeCostModel m;
    std::vector<TierId> on_disk(64, TierId::Disk);
    const uint64_t bytes = 8 << 20;
    auto free_plan = plan_reuse(on_disk, 64 * 65, 64, bytes, ssd, m, 1.0, UINT64_MAX);
    auto full_plan = plan_reuse(on_disk, 64 * 65, 64, bytes, ssd, m, 1.0, 0);
    EXPECT_EQ(free_plan.blocks, 64u);
    EXPECT_EQ(full_plan.blocks, free_plan.blocks);
    EXPECT_DOUBLE_EQ(free_plan.displacement_us, 0.0);
    EXPECT_NEAR(full_plan.displacement_us, 65 * ssd.displacement_us(bytes), 1e-6);
    // Reusing blocks already in HBM avoids displacement entirely for them.
    std::vector<TierId> in_hbm(64, TierId::HBM);
    auto hbm_plan = plan_reuse(in_hbm, 64 * 65, 64, bytes, ssd, m, 1.0, 0);
    EXPECT_EQ(hbm_plan.blocks, 64u);
    EXPECT_NEAR(hbm_plan.displacement_us, 1 * ssd.displacement_us(bytes), 1e-6);
}
