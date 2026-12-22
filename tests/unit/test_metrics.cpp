// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "stateflow/metrics.hpp"
#include "stateflow/report.hpp"

using namespace stateflow;

TEST(Metrics, NearestRankPercentiles) {
    std::vector<double> v;
    for (int i = 1; i <= 100; ++i) v.push_back(i);
    auto s = summarize(v);
    EXPECT_EQ(s.count, 100u);
    EXPECT_DOUBLE_EQ(s.p50, 50);
    EXPECT_DOUBLE_EQ(s.p95, 95);
    EXPECT_DOUBLE_EQ(s.p99, 99);
    EXPECT_DOUBLE_EQ(s.min, 1);
    EXPECT_DOUBLE_EQ(s.max, 100);
    EXPECT_DOUBLE_EQ(s.mean, 50.5);
    EXPECT_EQ(summarize({}).count, 0u);
    EXPECT_DOUBLE_EQ(summarize({7}).p99, 7);
}

TEST(Metrics, FairnessAndVariation) {
    EXPECT_DOUBLE_EQ(jain_index({1, 1, 1, 1}), 1.0);
    EXPECT_DOUBLE_EQ(jain_index({1, 0, 0, 0}), 0.25);
    EXPECT_DOUBLE_EQ(coefficient_of_variation({5, 5, 5}), 0.0);
    EXPECT_GT(coefficient_of_variation({1, 9}), 0.5);
}

TEST(Metrics, SummaryJsonScales) {
    auto j = summarize({1000, 2000}).to_json(1e-3);
    EXPECT_DOUBLE_EQ(j.get_double("max"), 2.0);
}

TEST(Report, RendersEveryDocumentShape) {
    json::Value results =
        json::parse(R"({"name": "x", "modeled": {"ttft_ms": {"p50": 1.5}}, "cache": {"token_hit_rate": 0.5}})");
    auto md = render_markdown(results);
    EXPECT_NE(md.find("# StateFlow simulation report: x"), std::string::npos);
    EXPECT_NE(md.find("50.0%"), std::string::npos);
    json::Value cmp;
    cmp.set("name", "c");
    json::Value runs{json::Array{}};
    runs.push_back(results);
    cmp.set("runs", runs);
    EXPECT_NE(render_markdown(cmp).find("| Policy |"), std::string::npos);
    json::Value bench = json::parse(R"({"benchmark": "tiers", "results": []})");
    EXPECT_NE(render_markdown(bench).find("tier benchmark"), std::string::npos);
}
