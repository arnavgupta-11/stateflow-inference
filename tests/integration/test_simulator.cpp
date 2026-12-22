// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <string>

#include "stateflow/event.hpp"
#include "stateflow/simulator.hpp"
#include "stateflow/trace.hpp"
#include "test_util.hpp"

using namespace stateflow;
using namespace sftest;

namespace {

json::Value cfg_json(const std::string& dir, const std::string& pattern = "shared_prefix", int n = 300) {
    auto v = json::parse(R"({
      "name": "sim-test", "seed": 5,
      "model": {"num_layers": 4, "num_attention_heads": 4, "num_kv_heads": 2, "head_dim": 64, "block_tokens": 32},
      "workers": [{"id": "w0"}, {"id": "w1"}, {"id": "w2"}, {"id": "w3"}],
      "memory_tiers": [
        {"id": "hbm", "type": "simulated", "capacity_bytes": 16777216},
        {"id": "host", "type": "memory", "capacity_bytes": 33554432},
        {"id": "disk", "type": "filesystem", "capacity_bytes": 134217728}
      ],
      "scheduler": {"policy": "adaptive"},
      "cache": {"materialize_bytes": 128},
      "workload": {"prefix_tokens": 512, "num_prefixes": 6, "rate_rps": 40,
                   "document_tokens": 1024, "long_tokens_min": 2048, "long_tokens_max": 4096}
    })");
    v.find_mut("cache")->set("data_dir", dir);
    v.find_mut("workload")->set("pattern", pattern);
    v.find_mut("workload")->set("request_count", n);
    return v;
}

SimulationResult run(const json::Value& v) {
    auto cfg = SimulationConfig::from_json(v);
    Simulator sim(cfg, load_requests(cfg));
    return sim.run();
}

double modeled(const SimulationResult& r, const char* metric, const char* stat) {
    return r.results.find("modeled")->find(metric)->get_double(stat);
}

}  // namespace

TEST(Simulator, ModeledResultsAreDeterministic) {
    TempDir d;
    auto a = run(cfg_json(d.path.string()));
    auto b = run(cfg_json(d.path.string()));
    EXPECT_EQ(a.results.find("modeled")->find("ttft_ms")->dump(), b.results.find("modeled")->find("ttft_ms")->dump());
    EXPECT_EQ(a.results.find("cache")->dump(), b.results.find("cache")->dump());
    ASSERT_EQ(a.requests.size(), b.requests.size());
    for (std::size_t i = 0; i < a.requests.size(); ++i) {
        EXPECT_EQ(a.requests[i].worker, b.requests[i].worker);
        EXPECT_EQ(a.requests[i].completion, b.requests[i].completion);
    }
}

TEST(Simulator, EveryPatternCompletes) {
    TempDir d;
    for (const char* p : {"shared_prefix", "multi_turn", "agent", "long_context", "burst", "thrashing",
                          "worker_failure", "mixed_priority"}) {
        auto r = run(cfg_json(d.path.string(), p, 150));
        auto completed = r.results.find("modeled")->get_int("completed");
        auto rejected = r.results.find("modeled")->get_int("rejected");
        EXPECT_EQ(completed + rejected, 150) << p;
        EXPECT_EQ(rejected, 0) << p;
    }
}

TEST(Simulator, CachingReducesTtftForSharedPrefixes) {
    TempDir d;
    auto with = run(cfg_json(d.path.string()));
    auto v = apply_preset(cfg_json(d.path.string()), "no_cache");
    auto without = run(v);
    EXPECT_GT(with.results.find("cache")->get_double("token_hit_rate"), 0.5);
    EXPECT_DOUBLE_EQ(without.results.find("cache")->get_double("token_hit_rate"), 0.0);
    EXPECT_LT(modeled(with, "ttft_ms", "p50"), modeled(without, "ttft_ms", "p50"));
    EXPECT_GT(with.results.find("modeled")->get_double("prefill_compute_avoided_s"), 0.0);
}

TEST(Simulator, MultiTurnReusesConversationHistory) {
    TempDir d;
    auto r = run(cfg_json(d.path.string(), "multi_turn", 240));
    EXPECT_GT(r.results.find("cache")->get_double("token_hit_rate"), 0.5);
    auto nores = cfg_json(d.path.string(), "multi_turn", 240);
    json::set_path(nores, "cache.cache_responses", "false");
    auto r2 = run(nores);
    EXPECT_LT(r2.results.find("cache")->get_double("token_hit_rate"),
              r.results.find("cache")->get_double("token_hit_rate"));
}

TEST(Simulator, WorkerFailureRedispatchesAndRecovers) {
    TempDir d;
    auto v = cfg_json(d.path.string(), "worker_failure", 400);
    v.set("faults", json::parse(R"({"worker_failures": [{"worker": "w1", "at_us": 3000000, "recover_at_us": 6000000},
                                                          {"worker": "w2", "at_us": 4000000}]})"));
    auto cfg = SimulationConfig::from_json(v);
    Simulator sim(cfg, load_requests(cfg));
    auto r = sim.run();
    EXPECT_EQ(r.results.find("faults")->get_int("worker_failures"), 2);
    EXPECT_EQ(r.results.find("modeled")->get_int("completed"), 400);
    EXPECT_EQ(r.results.find("index")->get_int("final_divergence"), 0);
    EXPECT_FALSE(sim.index().worker_alive(WorkerId(2)));
    EXPECT_TRUE(sim.index().worker_alive(WorkerId(1)));
    // No request was served by w2 after it died.
    for (const auto& rec : r.requests)
        if (rec.worker == WorkerId(2)) EXPECT_LT(rec.start, 4000000);
}

TEST(Simulator, AllWorkersDeadRejectsRemainingRequests) {
    TempDir d;
    auto v = cfg_json(d.path.string(), "shared_prefix", 100);
    v.set("faults",
          json::parse(R"({"worker_failures": [{"worker": "w0", "at_us": 100000}, {"worker": "w1", "at_us": 100000},
                                                          {"worker": "w2", "at_us": 100000}, {"worker": "w3", "at_us": 100000}]})"));
    auto r = run(v);
    EXPECT_GT(r.results.find("modeled")->get_int("rejected"), 80);
}

TEST(Simulator, DisaggregatedPrefillDecodeHandsOffKv) {
    TempDir d;
    auto v = cfg_json(d.path.string(), "shared_prefix", 200);
    json::set_path(v, "workers", R"([{"id": "p0", "role": "prefill"}, {"id": "p1", "role": "prefill"},
                                     {"id": "d0", "role": "decode"}, {"id": "d1", "role": "decode"}])");
    auto r = run(v);
    EXPECT_EQ(r.results.find("modeled")->get_int("completed"), 200);
    EXPECT_GT(r.results.find("modeled")->find("transfer")->get_int("kv_handoff_bytes"), 0);
    for (const auto& rec : r.requests) {
        EXPECT_TRUE(rec.worker == WorkerId(0) || rec.worker == WorkerId(1));
        EXPECT_TRUE(rec.decode_worker == WorkerId(2) || rec.decode_worker == WorkerId(3));
        EXPECT_GT(rec.handoff_us, 0.0);
        EXPECT_GE(rec.first_token, rec.prefill_done);
    }
}

TEST(Simulator, AdmissionControlRejectsBatchUnderOverload) {
    TempDir d;
    auto v = cfg_json(d.path.string(), "mixed_priority", 400);
    json::set_path(v, "workload.rate_rps", "400");
    json::set_path(v, "scheduler.admission_control", "true");
    json::set_path(v, "scheduler.max_queue_delay_us", R"({"batch": 200000})");
    auto r = run(v);
    EXPECT_GT(r.results.find("modeled")->get_int("rejected"), 0);
    for (const auto& rec : r.requests)
        if (rec.rejected) EXPECT_EQ(rec.priority, Priority::Batch);
}

TEST(Simulator, PeerPullHappensWhenOwnerIsBusy) {
    TempDir d;
    auto v = cfg_json(d.path.string(), "burst", 600);
    json::set_path(v, "workload.burst_rate_rps", "400");
    json::set_path(v, "workload.num_prefixes", "2");
    json::set_path(v, "workload.prefix_tokens", "2048");
    auto r = run(v);
    EXPECT_GT(r.results.find("cache")->get_int("reused_tokens_peer"), 0);
    EXPECT_GT(r.results.find("modeled")->find("transfer")->get_int("p2p_bytes"), 0);
}

TEST(Simulator, TtlPolicyExpiresIdleBlocks) {
    TempDir d;
    auto v = apply_preset(cfg_json(d.path.string(), "shared_prefix", 200), "ttl");
    json::set_path(v, "eviction.ttl_us", "500000");
    auto r = run(v);
    EXPECT_GT(r.results.find("cache")->get_int("expirations"), 0);
}

TEST(Simulator, ChecksumCorruptionIsDetectedNeverServed) {
    TempDir d;
    auto v = cfg_json(d.path.string(), "thrashing", 300);
    json::set_path(v, "faults.checksum_corruption_probability", "0.2");
    auto r = run(v);
    EXPECT_EQ(r.results.find("modeled")->get_int("completed"), 300);
    EXPECT_GT(r.results.find("cache")->get_int("checksum_failures"), 0);
}

TEST(Simulator, JournalRecordsEventsForReplay) {
    TempDir d;
    auto v = cfg_json(d.path.string(), "shared_prefix", 50);
    auto path = (d.path / (EventJournal::sqlite_available() ? "j.db" : "j.jsonl")).string();
    v.set("output", json::Value(json::Object{}));
    v.find_mut("output")->set("journal_path", path);
    auto r = run(v);
    auto events = EventJournal::read_all(path);
    EXPECT_EQ(static_cast<int64_t>(events.size()), r.results.find("index")->get_int("events_published"));
}

TEST(Simulator, FinalStateDescribesBlocks) {
    TempDir d;
    auto r = run(cfg_json(d.path.string(), "shared_prefix", 50));
    ASSERT_TRUE(r.final_state.is_array());
    ASSERT_EQ(r.final_state.as_array().size(), 4u);
    std::size_t blocks = 0;
    for (const auto& w : r.final_state.as_array()) {
        for (const auto& b : w.find("blocks")->as_array()) {
            EXPECT_EQ(b.get_string("block_id").size(), 32u);
            EXPECT_EQ(b.get_string("state").rfind("RESIDENT_T", 0), 0u);
            ++blocks;
        }
    }
    EXPECT_GT(blocks, 0u);
}

TEST(Simulator, RequestsCsvIsWritten) {
    TempDir d;
    auto r = run(cfg_json(d.path.string(), "shared_prefix", 20));
    auto path = (d.path / "r.csv").string();
    write_requests_csv(path, r.requests);
    std::ifstream in(path);
    std::string line;
    int lines = 0;
    while (std::getline(in, line)) ++lines;
    EXPECT_EQ(lines, 21);
}

TEST(Simulator, ReplayOfWrittenTraceMatchesGeneration) {
    TempDir d;
    auto v = cfg_json(d.path.string(), "agent", 120);
    auto cfg = SimulationConfig::from_json(v);
    auto reqs = load_requests(cfg);
    auto trace = (d.path / "t.jsonl").string();
    write_trace(trace, reqs);
    json::set_path(v, "workload.trace", "\"" + trace + "\"");
    auto a = run(cfg_json(d.path.string(), "agent", 120));
    auto b = run(v);
    EXPECT_EQ(a.results.find("modeled")->find("ttft_ms")->dump(), b.results.find("modeled")->find("ttft_ms")->dump());
}

TEST(Simulator, RequestsLongerThanTheModelContextAreRejectedUpFront) {
    TempDir d;
    auto cfg = SimulationConfig::from_json(cfg_json(d.path.string()));
    Request r;
    r.id = RequestId(7);
    r.prompt = {Segment{1, cfg.model.max_context + 1, {}}};
    r.output_tokens = 4;
    try {
        Simulator sim(cfg, {r});
        ADD_FAILURE() << "expected the oversized request to be rejected";
    } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string(e.what()).find("request 7"), std::string::npos) << e.what();
        EXPECT_NE(std::string(e.what()).find("max_context"), std::string::npos) << e.what();
    }
    // A prompt that fits alone but not together with its output is rejected too.
    r.prompt = {Segment{1, cfg.model.max_context - 10, {}}};
    r.output_tokens = 11;
    EXPECT_THROW(Simulator(cfg, {r}), std::invalid_argument);
    r.output_tokens = 10;
    EXPECT_NO_THROW(Simulator(cfg, {r}));
}
