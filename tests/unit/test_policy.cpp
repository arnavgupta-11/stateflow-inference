// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <cstdint>
#include <map>

#include "stateflow/policy.hpp"

using namespace stateflow;

namespace {
BlockHash B(uint64_t i) {
    return BlockHash{0, i};
}
auto all = [](const BlockHash&) { return true; };
auto no_info = [](const BlockHash&) { return VictimInfo{}; };
}  // namespace

TEST(Eviction, LruEvictsLeastRecentlyUsed) {
    auto p = make_eviction_policy(EvictionPolicyKind::LRU);
    for (uint64_t i = 1; i <= 3; ++i) p->on_insert(B(i), static_cast<SimTimeUs>(i));
    p->on_access(B(1), 10);
    EXPECT_EQ(*p->choose_victim(all, no_info, 11), B(2));
}

TEST(Eviction, FifoIgnoresAccess) {
    auto p = make_eviction_policy(EvictionPolicyKind::FIFO);
    for (uint64_t i = 1; i <= 3; ++i) p->on_insert(B(i), static_cast<SimTimeUs>(i));
    p->on_access(B(1), 10);
    EXPECT_EQ(*p->choose_victim(all, no_info, 11), B(1));
}

TEST(Eviction, LfuEvictsLeastFrequent) {
    auto p = make_eviction_policy(EvictionPolicyKind::LFU);
    for (uint64_t i = 1; i <= 3; ++i) p->on_insert(B(i), 0);
    p->on_access(B(1), 1);
    p->on_access(B(1), 2);
    p->on_access(B(3), 3);
    EXPECT_EQ(*p->choose_victim(all, no_info, 4), B(2));
}

TEST(Eviction, VictimRespectsEligibility) {
    for (auto k : {EvictionPolicyKind::LRU, EvictionPolicyKind::FIFO, EvictionPolicyKind::LFU, EvictionPolicyKind::TTL,
                   EvictionPolicyKind::CostAware, EvictionPolicyKind::PrefixAware}) {
        auto p = make_eviction_policy(k);
        for (uint64_t i = 1; i <= 4; ++i) p->on_insert(B(i), static_cast<SimTimeUs>(i));
        auto only3 = [](const BlockHash& h) { return h == B(3); };
        auto v = p->choose_victim(only3, no_info, 5);
        ASSERT_TRUE(v.has_value());
        EXPECT_EQ(*v, B(3));
        auto none = [](const BlockHash&) { return false; };
        EXPECT_FALSE(p->choose_victim(none, no_info, 5).has_value());
    }
}

TEST(Eviction, RemoveStopsTracking) {
    auto p = make_eviction_policy(EvictionPolicyKind::LRU);
    p->on_insert(B(1), 0);
    p->on_insert(B(2), 0);
    p->on_remove(B(1));
    EXPECT_EQ(p->size(), 1u);
    EXPECT_EQ(*p->choose_victim(all, no_info, 1), B(2));
}

TEST(Eviction, CostAwareKeepsExpensiveFrequentBlocks) {
    VictimInfo cheap{1000, 64, 0, 0, 0, 0, 0, 100.0};
    VictimInfo costly{1000, 64, 20, 0, 0, 0, 0, 100000.0};
    EXPECT_GT(cost_aware_score(costly, 0, 1e6), cost_aware_score(cheap, 0, 1e6));
    VictimInfo hot = cheap;
    hot.access_count = 50;
    EXPECT_GT(cost_aware_score(hot, 0, 1e6), cost_aware_score(cheap, 0, 1e6));
    VictimInfo stale = costly;
    stale.last_accessed_at = 0;
    EXPECT_LT(cost_aware_score(stale, 100'000'000, 1e6), cost_aware_score(stale, 0, 1e6));

    std::map<BlockHash, VictimInfo> info = {{B(1), cheap}, {B(2), costly}};
    auto p = make_eviction_policy(EvictionPolicyKind::CostAware);
    p->on_insert(B(1), 0);
    p->on_insert(B(2), 0);
    auto v = p->choose_victim(all, [&](const BlockHash& h) { return info[h]; }, 0);
    EXPECT_EQ(*v, B(1));
}

TEST(Eviction, PrefixAwareEvictsLeavesBeforeSharedAncestors) {
    VictimInfo root{1000, 64, 0, 5, 1, 0, 0, 3000.0};
    VictimInfo leaf{1000, 64, 3, 0, 1, 0, 0, 3000.0};
    EXPECT_GT(prefix_aware_score(root, 0, 1e6), prefix_aware_score(leaf, 0, 1e6));
    std::map<BlockHash, VictimInfo> info = {{B(1), root}, {B(2), leaf}};
    auto p = make_eviction_policy(EvictionPolicyKind::PrefixAware);
    p->on_insert(B(1), 0);
    p->on_insert(B(2), 0);
    EXPECT_EQ(*p->choose_victim(all, [&](const BlockHash& h) { return info[h]; }, 0), B(2));
}

TEST(Eviction, ParseNames) {
    EXPECT_EQ(*eviction_policy_from_string("lru"), EvictionPolicyKind::LRU);
    EXPECT_EQ(*eviction_policy_from_string("prefix_aware"), EvictionPolicyKind::PrefixAware);
    EXPECT_FALSE(eviction_policy_from_string("random").has_value());
    for (auto k : {EvictionPolicyKind::LRU, EvictionPolicyKind::FIFO, EvictionPolicyKind::LFU, EvictionPolicyKind::TTL,
                   EvictionPolicyKind::CostAware, EvictionPolicyKind::PrefixAware})
        EXPECT_EQ(*eviction_policy_from_string(to_string(k)), k);
}

TEST(Eviction, PrefixAwareNeverEvictsAnAncestorWhileLeavesExist) {
    // Even a cheap, cold leaf is preferred over an expensive, hot interior block.
    VictimInfo interior{1000, 64, 0, 1, 100, 0, 0, 5.0};
    VictimInfo leaf{1000, 64, 40, 0, 0, 0, 0, 1e9};
    EXPECT_GT(prefix_aware_score(interior, 0, 1e6), prefix_aware_score(leaf, 0, 1e6));
}
