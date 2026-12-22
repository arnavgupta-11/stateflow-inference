// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <stdexcept>

#include "stateflow/config.hpp"

using namespace stateflow;

namespace {
json::Value base() {
    return json::parse(R"({
      "name": "t", "seed": 3,
      "model": {"block_tokens": 32, "kv_dtype": "fp16"},
      "workers": [{"id": "a"}, {"id": "b", "queue_capacity": 8}],
      "memory_tiers": [
        {"id": "disk", "type": "filesystem", "capacity_bytes": 4000},
        {"id": "hbm", "type": "simulated", "capacity_bytes": 1000, "latency_us": 2, "bandwidth_bytes_per_second": 1e12}
      ],
      "scheduler": {"policy": "prefix"},
      "eviction": {"policy": "lfu"},
      "workload": {"pattern": "agent", "request_count": 10}
    })");
}
}  // namespace

TEST(Config, ParsesAndSortsTiers) {
    auto c = SimulationConfig::from_json(base());
    EXPECT_EQ(c.name, "t");
    EXPECT_EQ(c.block_tokens, 32u);
    ASSERT_EQ(c.workers.size(), 2u);
    EXPECT_EQ(c.workers[1].queue_capacity, 8u);
    ASSERT_EQ(c.tiers.size(), 2u);
    EXPECT_EQ(c.tiers[0].id, TierId::HBM);
    EXPECT_EQ(c.tiers[1].id, TierId::Disk);
    EXPECT_DOUBLE_EQ(c.tiers[0].cost.latency_us, 2.0);
    EXPECT_EQ(c.scheduler.policy, SchedulerPolicyKind::LongestPrefix);
    EXPECT_EQ(c.eviction, EvictionPolicyKind::LFU);
    EXPECT_EQ(c.block_bytes(), c.model.kv_bytes_per_token() * 32);
}

TEST(Config, CollectsAllErrors) {
    auto v = base();
    json::set_path(v, "model.kv_dtype", "\"fp5\"");
    json::set_path(v, "workers.1.id", "\"a\"");
    json::set_path(v, "memory_tiers.0.capacity_bytes", "0");
    json::set_path(v, "scheduler.policy", "\"psychic\"");
    json::set_path(v, "faults.event_drop_probability", "2");
    auto errs = validate_config(v);
    EXPECT_GE(errs.size(), 5u);
    EXPECT_THROW(SimulationConfig::from_json(v), ConfigError);
}

TEST(Config, DisaggregationNeedsBothRoles) {
    auto v = base();
    json::set_path(v, "workers.0.role", "\"prefill\"");
    EXPECT_FALSE(validate_config(v).empty());
    json::set_path(v, "workers.1.role", "\"decode\"");
    EXPECT_TRUE(validate_config(v).empty());
}

TEST(Config, WorkerFailureMustNameKnownWorker) {
    auto v = base();
    v.set("faults", json::parse(R"({"worker_failures": [{"worker": "zz", "at_us": 5}]})"));
    EXPECT_FALSE(validate_config(v).empty());
    v.set("faults", json::parse(R"({"worker_failures": [{"worker": "a", "at_us": 5, "recover_at_us": 9}]})"));
    EXPECT_TRUE(validate_config(v).empty());
}

TEST(Config, PresetsRewriteConfiguration) {
    auto v = base();
    auto nc = SimulationConfig::from_json(apply_preset(v, "no_cache"));
    EXPECT_FALSE(nc.cache_enabled);
    auto ad = SimulationConfig::from_json(apply_preset(v, "adaptive_no_p2p"));
    EXPECT_EQ(ad.scheduler.policy, SchedulerPolicyKind::Adaptive);
    EXPECT_FALSE(ad.scheduler.allow_peer_pull);
    auto hb = SimulationConfig::from_json(apply_preset(v, "hbm_only"));
    ASSERT_EQ(hb.tiers.size(), 1u);
    EXPECT_EQ(hb.tiers[0].id, TierId::HBM);
    auto combo = SimulationConfig::from_json(apply_preset(v, "affinity+fifo"));
    EXPECT_EQ(combo.scheduler.policy, SchedulerPolicyKind::CacheAffinity);
    EXPECT_EQ(combo.eviction, EvictionPolicyKind::FIFO);
    auto ttl = SimulationConfig::from_json(apply_preset(v, "ttl"));
    EXPECT_GT(ttl.eviction_params.ttl_us, 0);
    EXPECT_THROW(apply_preset(v, "warp_drive"), std::runtime_error);
    for (const auto& p : known_presets()) EXPECT_TRUE(validate_config(apply_preset(v, p)).empty()) << p;
}
