// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>

#include "stateflow/trace.hpp"
#include "test_util.hpp"

using namespace stateflow;

namespace {
WorkloadSpec spec(WorkloadPattern p, uint32_t n = 300) {
    WorkloadSpec s;
    s.pattern = p;
    s.request_count = n;
    s.seed = 7;
    s.prefix_tokens = 512;
    s.document_tokens = 1024;
    s.long_tokens_min = 2048;
    s.long_tokens_max = 4096;
    return s;
}
}  // namespace

TEST(Workload, EveryPatternGeneratesSortedRequests) {
    for (int i = 0; i <= static_cast<int>(WorkloadPattern::MixedPriority); ++i) {
        auto p = static_cast<WorkloadPattern>(i);
        auto reqs = generate_workload(spec(p));
        EXPECT_EQ(reqs.size(), 300u) << to_string(p);
        for (std::size_t k = 1; k < reqs.size(); ++k) {
            EXPECT_LE(reqs[k - 1].arrival_us, reqs[k].arrival_us);
            EXPECT_EQ(reqs[k].id.value, k);
        }
        for (const auto& r : reqs) {
            EXPECT_GT(r.prompt_tokens(), 0u);
            EXPECT_GT(r.output_tokens, 0u);
        }
    }
}

TEST(Workload, FixedSeedIsReproducible) {
    auto a = generate_workload(spec(WorkloadPattern::Agent));
    auto b = generate_workload(spec(WorkloadPattern::Agent));
    ASSERT_EQ(a.size(), b.size());
    for (std::size_t i = 0; i < a.size(); ++i) EXPECT_EQ(a[i].to_json().dump(), b[i].to_json().dump());
    auto s = spec(WorkloadPattern::Agent);
    s.seed = 8;
    auto c = generate_workload(s);
    EXPECT_NE(a[0].to_json().dump(), c[0].to_json().dump());
}

TEST(Workload, SharedPrefixRequestsShareLeadingBlocks) {
    auto s = spec(WorkloadPattern::SharedPrefix);
    s.num_prefixes = 2;
    auto reqs = generate_workload(s);
    std::map<BlockHash, int> first_block;
    for (const auto& r : reqs) {
        auto chain = request_chain(r, sftest::kModel, 64, false);
        ASSERT_GE(chain.size(), 8u);
        ++first_block[chain[0]];
    }
    EXPECT_LE(first_block.size(), 2u);
}

TEST(Workload, MultiTurnExtendsHistory) {
    auto s = spec(WorkloadPattern::MultiTurn, 60);
    s.turns = 6;
    auto reqs = generate_workload(s);
    std::map<uint64_t, std::vector<const Request*>> by_session;
    for (const auto& r : reqs) by_session[r.session].push_back(&r);
    for (auto& [sess, turns] : by_session) {
        for (std::size_t t = 1; t < turns.size(); ++t) {
            auto prev = turns[t - 1]->tokens(true);
            auto cur = turns[t]->tokens(false);
            ASSERT_GT(cur.size(), prev.size());
            EXPECT_TRUE(std::equal(prev.begin(), prev.end(), cur.begin())) << "session " << sess;
        }
    }
}

TEST(Workload, MixedPriorityHasBothClasses) {
    auto reqs = generate_workload(spec(WorkloadPattern::MixedPriority, 500));
    int inter = 0, batch = 0;
    for (const auto& r : reqs) {
        inter += r.priority == Priority::Interactive;
        batch += r.priority == Priority::Batch;
    }
    EXPECT_GT(inter, 250);
    EXPECT_GT(batch, 50);
}

TEST(Workload, BurstyArrivalsAreClustered) {
    auto s = spec(WorkloadPattern::Burst, 2000);
    s.rate_rps = 1;
    s.burst_rate_rps = 200;
    s.burst_on_s = 1;
    s.burst_off_s = 9;
    auto reqs = generate_workload(s);
    int in_burst = 0;
    for (const auto& r : reqs) {
        double phase = std::fmod(static_cast<double>(r.arrival_us) / 1e6, 10.0);
        in_burst += phase < 1.0;
    }
    EXPECT_GT(in_burst, 1800);
}

TEST(Workload, ThrashingUsesManyUniformPrefixes) {
    auto reqs = generate_workload(spec(WorkloadPattern::Thrashing, 1000));
    std::set<BlockHash> roots;
    for (const auto& r : reqs) roots.insert(request_chain(r, sftest::kModel, 64, false)[0]);
    EXPECT_GT(roots.size(), 300u);
}

TEST(Workload, CrossTenantSharingControlsNamespace) {
    auto s = spec(WorkloadPattern::SharedPrefix, 200);
    s.tenants = 2;
    s.num_prefixes = 1;
    auto isolated = generate_workload(s);
    std::set<BlockHash> roots;
    for (const auto& r : isolated) roots.insert(request_chain(r, sftest::kModel, 64, false)[0]);
    EXPECT_EQ(roots.size(), 2u);  // same prompt, two tenant namespaces
    s.cross_tenant_sharing = true;
    roots.clear();
    for (const auto& r : generate_workload(s)) roots.insert(request_chain(r, sftest::kModel, 64, false)[0]);
    EXPECT_EQ(roots.size(), 1u);
}

TEST(Workload, TraceRoundTrip) {
    sftest::TempDir d;
    auto reqs = generate_workload(spec(WorkloadPattern::Agent, 50));
    auto path = (d.path / "t.jsonl").string();
    write_trace(path, reqs);
    auto back = read_trace(path);
    ASSERT_EQ(back.size(), reqs.size());
    for (std::size_t i = 0; i < reqs.size(); ++i) EXPECT_EQ(back[i].to_json().dump(), reqs[i].to_json().dump());
}

TEST(Workload, TraceErrorsReportLine) {
    sftest::TempDir d;
    auto path = (d.path / "bad.jsonl").string();
    {
        std::ofstream o(path);
        o << "# comment\n{\"id\":1,\"prompt\":[{\"seed\":1,\"len\":4}]}\n{not json}\n";
    }
    try {
        read_trace(path);
        ADD_FAILURE() << "expected an exception";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find(":3:"), std::string::npos);
    }
}

TEST(Workload, SpecJsonRoundTripAndErrors) {
    auto s = spec(WorkloadPattern::LongContext);
    auto back = WorkloadSpec::from_json(s.to_json(), 0);
    EXPECT_EQ(back.to_json().dump(), s.to_json().dump());
    EXPECT_THROW(WorkloadSpec::from_json(json::parse(R"({"pattern": "nope"})"), 0), std::runtime_error);
}
