// SPDX-License-Identifier: Apache-2.0
// Integration scenarios 1-8 from the specification (section 17).
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "stateflow/cache_index.hpp"
#include "stateflow/scheduler.hpp"
#include "stateflow/simulator.hpp"
#include "test_util.hpp"

using namespace stateflow;
using namespace sftest;

namespace {

json::Value small_config(const std::string& dir, uint64_t hbm_blocks = 64, uint64_t host_blocks = 128,
                         uint64_t disk_blocks = 512) {
    // Small model: 2 layers x 2 kv-heads x 64 dim x fp16 = 1 KiB/token -> 16 KiB per 16-token block.
    auto v = json::parse(R"({
      "name": "scenario", "seed": 11,
      "model": {"num_layers": 2, "num_attention_heads": 2, "num_kv_heads": 2, "head_dim": 64, "block_tokens": 16},
      "workers": [{"id": "w0"}, {"id": "w1"}, {"id": "w2"}],
      "memory_tiers": [
        {"id": "hbm", "type": "simulated"}, {"id": "host", "type": "memory"}, {"id": "disk", "type": "filesystem"}
      ],
      "scheduler": {"policy": "prefix"},
      "cache": {"materialize_bytes": 64},
      "workload": {"pattern": "shared_prefix", "request_count": 10}
    })");
    const uint64_t block = 16 * 1024;
    json::set_path(v, "memory_tiers.0.capacity_bytes", std::to_string(hbm_blocks * block));
    json::set_path(v, "memory_tiers.1.capacity_bytes", std::to_string(host_blocks * block));
    json::set_path(v, "memory_tiers.2.capacity_bytes", std::to_string(disk_blocks * block));
    v.find_mut("cache")->set("data_dir", dir);
    return v;
}

Request make_request(uint64_t id, SimTimeUs at, uint64_t prefix_seed, uint32_t prefix_len, uint64_t suffix_seed,
                     uint32_t suffix_len = 20) {
    Request r;
    r.id = RequestId(id);
    r.arrival_us = at;
    r.prompt = {Segment{prefix_seed, prefix_len, {}}, Segment{suffix_seed, suffix_len, {}}};
    r.output_tokens = 4;
    return r;
}

}  // namespace

// Scenario 1: one worker generates a prefix; a later request with the same prefix finds it.
TEST(Scenario, S1_CacheReuse) {
    TempDir d;
    auto cfg = SimulationConfig::from_json(small_config(d.path.string()));
    std::vector<Request> reqs = {make_request(0, 0, 100, 160, 1), make_request(1, 1'000'000, 100, 160, 2)};
    Simulator sim(cfg, reqs);
    auto res = sim.run();
    ASSERT_EQ(res.requests.size(), 2u);
    EXPECT_EQ(res.requests[0].reused_tokens(), 0u);
    EXPECT_EQ(res.requests[1].local_reused_tokens, 160u);  // 10 full blocks of the shared prefix
    EXPECT_EQ(res.requests[1].worker, res.requests[0].worker);
    EXPECT_LT(res.requests[1].ttft_us(), res.requests[0].ttft_us());
}

// Scenario 2: fast-tier capacity is exceeded and valid blocks move down.
TEST(Scenario, S2_TierDemotion) {
    TempDir d;
    auto c = make_cache(d.path, 3, 3, 10);
    insert_chain(*c, 1, 8);
    std::size_t hbm = 0, host = 0, disk = 0;
    for (uint64_t i = 1; i <= 8; ++i) {
        auto v = c->lookup(H(i));
        ASSERT_TRUE(v.has_value());
        hbm += v->tier == TierId::HBM;
        host += v->tier == TierId::Host;
        disk += v->tier == TierId::Disk;
        EXPECT_EQ(*c->read_payload(H(i)), payload(H(i)));  // payload intact after demotion
    }
    EXPECT_EQ(hbm, 3u);
    EXPECT_EQ(host, 3u);
    EXPECT_EQ(disk, 2u);
    EXPECT_TRUE(c->check_invariants().empty());
}

// Scenario 3: a request needs a demoted prefix and StateFlow restores it.
TEST(Scenario, S3_CacheRestoration) {
    TempDir d;
    auto v = small_config(d.path.string(), 12, 64, 256);
    json::set_path(v, "workers", R"([{"id": "w0"}])");
    auto cfg = SimulationConfig::from_json(v);
    std::vector<Request> reqs;
    reqs.push_back(make_request(0, 0, 100, 160, 1));
    for (uint64_t i = 1; i <= 4; ++i)
        reqs.push_back(make_request(i, static_cast<SimTimeUs>(i) * 1'000'000, 200 + i, 160, 9));
    reqs.push_back(make_request(5, 10'000'000, 100, 160, 3));
    Simulator sim(cfg, reqs);
    auto res = sim.run();
    const auto& last = res.requests.back();
    EXPECT_EQ(last.local_reused_tokens, 160u);
    EXPECT_GT(last.blocks_promoted, 0u);
    EXPECT_GT(last.restore_us, 0.0);
    EXPECT_GT(res.results.find("cache")->get_int("promotions"), 0);
    EXPECT_GT(res.results.find("cache")->get_int("demotions"), 0);
}

// Scenario 4: three workers with different cached prefixes and queue loads.
TEST(Scenario, S4_WorkerRouting) {
    TempDir d;
    PrefixCacheIndex idx;
    EventBus bus;
    bus.subscribe([&](const CacheEvent& e) { idx.apply(e); });
    std::vector<std::unique_ptr<CacheManager>> caches;
    for (uint32_t w = 0; w < 3; ++w)
        caches.push_back(make_cache(d.path, 32, 0, 0, &bus, EvictionPolicyKind::LRU, WorkerId(w)));
    auto chain = insert_chain(*caches[0], 1, 12);  // worker 0: full prefix
    for (int i = 0; i < 6; ++i)
        caches[1]->insert(meta(chain[i], i ? chain[i - 1] : BlockHash{}, i), payload(chain[i]), 0);
    Request r;
    r.prompt = {Segment{1, 12 * 64, {}}};
    std::vector<WorkerView> views(3);
    for (uint32_t w = 0; w < 3; ++w) views[w].id = WorkerId(w);
    views[0].queue_length = 6;
    views[0].est_queue_delay_us = 2e6;
    TierCostTable tiers;
    tiers.tiers[0] = TierCostModel{1, 1e12};
    ComputeCostModel compute;
    NetworkModel net;
    auto prefix = idx.query(chain, kModel, 64);
    SchedulingContext ctx;
    ctx.request = &r;
    ctx.chain = chain;
    ctx.prompt_tokens = 12 * 64;
    ctx.block_tokens = 64;
    ctx.block_bytes = kBlockBytes;
    ctx.prefix = &prefix;
    ctx.workers = views;
    ctx.tier_costs = &tiers;
    ctx.compute = &compute;
    ctx.network = &net;
    auto decide = [&](SchedulerPolicyKind k) {
        SchedulerConfig c;
        c.policy = k;
        return make_scheduler(c)->decide(ctx);
    };
    EXPECT_EQ(decide(SchedulerPolicyKind::LongestPrefix).worker, WorkerId(0));  // longest match, ignores load
    EXPECT_EQ(decide(SchedulerPolicyKind::LeastQueued).worker, WorkerId(1));
    auto adaptive = decide(SchedulerPolicyKind::Adaptive);
    EXPECT_NE(adaptive.worker, WorkerId(0));                      // 2 s backlog outweighs the reuse
    EXPECT_GT(adaptive.local_blocks + adaptive.peer_blocks, 0u);  // but still reuses state
}

// Scenario 5: a transfer is deliberately failed; the source stays valid and the request falls back.
TEST(Scenario, S5_TransferFailure) {
    TempDir d;
    auto c = make_cache(d.path, 2, 4, 0);
    insert_chain(*c, 1, 4);  // H(1), H(2) demoted to host
    ASSERT_EQ(c->lookup(H(1))->tier, TierId::Host);
    c->tier(TierId::HBM)->faults().fail_next_puts(1);
    auto rep = c->promote(H(1), 10);
    EXPECT_NE(rep.status, CacheStatus::Ok);
    EXPECT_EQ(c->lookup(H(1))->tier, TierId::Host);
    EXPECT_EQ(*c->read_payload(H(1)), payload(H(1)));

    // Whole-system version: every request still completes, some fall back.
    auto v = small_config(d.path.string(), 8, 32, 128);
    json::set_path(v, "faults.transfer_failure_probability", "0.3");
    json::set_path(v, "workload.request_count", "150");
    json::set_path(v, "workload.prefix_tokens", "128");
    json::set_path(v, "workload.num_prefixes", "3");
    auto cfg = SimulationConfig::from_json(v);
    Simulator sim(cfg, load_requests(cfg));
    auto res = sim.run();
    EXPECT_EQ(res.results.find("modeled")->get_int("completed"), 150);
    EXPECT_GT(res.results.find("cache")->get_int("transfer_failures"), 0);
    for (std::size_t w = 0; w < sim.worker_count(); ++w) EXPECT_TRUE(sim.cache(w).check_invariants().empty());
}

// Scenario 6: the index receives inconsistent events; reconciliation restores it.
TEST(Scenario, S6_IndexRecovery) {
    TempDir d;
    auto v = small_config(d.path.string());
    json::set_path(v, "faults.event_drop_probability", "0.4");
    json::set_path(v, "workload.request_count", "200");
    json::set_path(v, "workload.prefix_tokens", "128");
    auto cfg = SimulationConfig::from_json(v);
    Simulator sim(cfg, load_requests(cfg));
    auto res = sim.run();
    EXPECT_EQ(res.results.find("modeled")->get_int("completed"), 200);  // stale hints never break correctness
    EXPECT_GT(res.results.find("index")->get_int("events_dropped"), 0);
    EXPECT_GT(res.results.find("index")->get_int("final_divergence"), 0);
    for (std::size_t w = 0; w < sim.worker_count(); ++w) {
        auto snap = sim.cache(w).snapshot();
        sim.index().reconcile(snap);
        EXPECT_TRUE(sim.index().diff(snap).consistent());
    }
    // Index reset followed by reconciliation also converges.
    sim.index().clear();
    for (std::size_t w = 0; w < sim.worker_count(); ++w) sim.index().reconcile(sim.cache(w).snapshot());
    for (std::size_t w = 0; w < sim.worker_count(); ++w)
        EXPECT_TRUE(sim.index().diff(sim.cache(w).snapshot()).consistent());

    // With periodic reconciliation enabled the run repairs itself.
    json::set_path(v, "faults.reconcile_interval_us", "500000");
    auto cfg2 = SimulationConfig::from_json(v);
    Simulator sim2(cfg2, load_requests(cfg2));
    auto res2 = sim2.run();
    EXPECT_GT(res2.results.find("index")->get_int("reconciliations"), 0);
    EXPECT_GT(res2.results.find("index")->get_int("reconcile_added") +
                  res2.results.find("index")->get_int("reconcile_removed"),
              0);
}

// Scenario 7: the cache exceeds its limits; active (pinned) blocks are never evicted.
TEST(Scenario, S7_MemoryPressure) {
    TempDir d;
    auto c = make_cache(d.path, 4, 0, 0);
    auto active = insert_chain(*c, 1, 4);
    for (auto& h : active) ASSERT_TRUE(c->pin(h));
    for (uint64_t i = 100; i < 120; ++i)
        EXPECT_EQ(c->insert(meta(H(i)), payload(H(i)), 1).status, CacheStatus::NoCapacity);
    for (auto& h : active) EXPECT_TRUE(c->contains_available(h));

    // System level: HBM smaller than many working sets.
    auto v = small_config(d.path.string(), 6, 8, 16);
    json::set_path(v, "workload.request_count", "120");
    json::set_path(v, "workload.prefix_tokens", "96");
    json::set_path(v, "workload.rate_rps", "200");
    auto cfg = SimulationConfig::from_json(v);
    Simulator sim(cfg, load_requests(cfg));
    auto res = sim.run();
    EXPECT_EQ(res.results.find("modeled")->get_int("completed"), 120);
    for (std::size_t w = 0; w < sim.worker_count(); ++w) {
        EXPECT_TRUE(sim.cache(w).check_invariants().empty());
        for (auto& u : sim.cache(w).tier_usage()) EXPECT_LE(u.used_bytes, u.capacity_bytes);
    }
}

// Scenario 8: same prompt, incompatible model or adapter fingerprints: no cache match.
TEST(Scenario, S8_ModelIncompatibility) {
    ModelFingerprint base, lora = base, fp8 = base;
    lora.adapter_id = "lora-support-bot";
    fp8.kv_dtype = KVDType::FP8;
    Request r;
    r.prompt = {Segment{42, 640, {}}};
    auto c_base = request_chain(r, base.digest(), 64, false);
    auto c_lora = request_chain(r, lora.digest(), 64, false);
    auto c_fp8 = request_chain(r, fp8.digest(), 64, false);
    for (std::size_t i = 0; i < c_base.size(); ++i) {
        EXPECT_NE(c_base[i], c_lora[i]);
        EXPECT_NE(c_base[i], c_fp8[i]);
    }
    // Even a forged hash match is rejected through the model digest check.
    TempDir d;
    PrefixCacheIndex idx;
    EventBus bus;
    bus.subscribe([&](const CacheEvent& e) { idx.apply(e); });
    auto c = make_cache(d.path, 16, 0, 0, &bus);
    for (std::size_t i = 0; i < c_base.size(); ++i) {
        auto m = meta(c_base[i], i ? c_base[i - 1] : BlockHash{}, static_cast<uint32_t>(i));
        m.model_digest = base.digest();
        c->insert(m, payload(c_base[i]), 0);
    }
    EXPECT_EQ(c->peek_longest_prefix(c_base, base.digest()), c_base.size());
    EXPECT_EQ(c->peek_longest_prefix(c_base, lora.digest()), 0u);
    EXPECT_EQ(c->peek_longest_prefix(c_lora, lora.digest()), 0u);
    EXPECT_EQ(idx.query(c_base, lora.digest(), 64).longest_blocks, 0u);
    EXPECT_EQ(idx.query(c_base, base.digest(), 64).longest_blocks, c_base.size());
}
