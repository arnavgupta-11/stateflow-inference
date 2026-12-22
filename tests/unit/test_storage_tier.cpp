// SPDX-License-Identifier: Apache-2.0
#include <cstdint>
#include <gtest/gtest.h>

#include <filesystem>
#include <vector>
#include <memory>
#include <stdexcept>

#include "stateflow/storage_tier.hpp"
#include "test_util.hpp"

using namespace stateflow;
using sftest::TempDir;

namespace {
std::vector<std::unique_ptr<StorageTier>> all_tiers(const TempDir& d, uint64_t cap) {
    std::vector<std::unique_ptr<StorageTier>> v;
    TierConfig c;
    c.capacity_bytes = cap;
    v.push_back(std::make_unique<SimulatedHBMTier>(c));
    v.push_back(std::make_unique<HostMemoryTier>(c));
    c.path = d.path / "disk";
    v.push_back(std::make_unique<LocalDiskTier>(c));
    c.path.clear();
    v.push_back(std::make_unique<RemoteTierSimulator>(c));
    return v;
}
}  // namespace

TEST(StorageTier, PutGetRemoveOnEveryTier) {
    TempDir d;
    for (auto& t : all_tiers(d, 10000)) {
        auto data = make_synthetic_payload(BlockHash{1, 1}, 300);
        ASSERT_TRUE(t->put(BlockHash{1, 1}, data, 1000));
        EXPECT_TRUE(t->contains(BlockHash{1, 1}));
        EXPECT_EQ(t->used_bytes(), 1000u);
        auto got = t->get(BlockHash{1, 1});
        ASSERT_TRUE(got.has_value());
        EXPECT_EQ(*got, data);
        EXPECT_TRUE(t->remove(BlockHash{1, 1}));
        EXPECT_FALSE(t->contains(BlockHash{1, 1}));
        EXPECT_EQ(t->used_bytes(), 0u);
        EXPECT_FALSE(t->get(BlockHash{1, 1}).has_value());
        EXPECT_FALSE(t->remove(BlockHash{1, 1}));
    }
}

TEST(StorageTier, CapacityIsEnforcedInLogicalBytes) {
    TempDir d;
    for (auto& t : all_tiers(d, 2500)) {
        auto data = make_synthetic_payload(BlockHash{1, 1}, 16);
        EXPECT_TRUE(t->put(BlockHash{1, 1}, data, 1000));
        EXPECT_TRUE(t->put(BlockHash{1, 2}, data, 1000));
        EXPECT_FALSE(t->put(BlockHash{1, 3}, data, 1000));  // would exceed 2500
        EXPECT_EQ(t->used_bytes(), 2000u);
        EXPECT_EQ(t->stats().rejected_capacity, 1u);
        // Replacing an existing key re-charges rather than double-charging.
        EXPECT_TRUE(t->put(BlockHash{1, 2}, data, 1500));
        EXPECT_EQ(t->used_bytes(), 2500u);
    }
}

TEST(StorageTier, ModeledFlagDistinguishesSimulatedTiers) {
    TempDir d;
    auto tiers = all_tiers(d, 100);
    EXPECT_TRUE(tiers[0]->is_modeled());
    EXPECT_FALSE(tiers[1]->is_modeled());
    EXPECT_FALSE(tiers[2]->is_modeled());
    EXPECT_TRUE(tiers[3]->is_modeled());
}

TEST(StorageTier, DiskFilesAreOwnerOnlyAndAtomic) {
    TempDir d;
    TierConfig c;
    c.capacity_bytes = 1 << 20;
    c.path = d.path / "disk";
    LocalDiskTier t(c);
    auto data = make_synthetic_payload(BlockHash{5, 5}, 1024);
    ASSERT_TRUE(t.put(BlockHash{5, 5}, data, 1024));
    auto p = t.path_for(BlockHash{5, 5});
    ASSERT_TRUE(std::filesystem::exists(p));
    EXPECT_FALSE(std::filesystem::exists(p.string() + ".tmp"));
    auto perms = std::filesystem::status(p).permissions();
    EXPECT_EQ(perms & std::filesystem::perms::group_all, std::filesystem::perms::none);
    EXPECT_EQ(perms & std::filesystem::perms::others_all, std::filesystem::perms::none);
    EXPECT_EQ(std::filesystem::file_size(p), 1024u);
}

TEST(StorageTier, FaultInjectionFailsAndCorrupts) {
    TempDir d;
    for (auto& t : all_tiers(d, 100000)) {
        auto data = make_synthetic_payload(BlockHash{2, 2}, 128);
        t->faults().fail_next_puts(1);
        EXPECT_FALSE(t->put(BlockHash{2, 2}, data, 10));
        EXPECT_EQ(t->used_bytes(), 0u);
        t->faults().corrupt_next_puts(1);
        ASSERT_TRUE(t->put(BlockHash{2, 2}, data, 10));
        auto got = t->get(BlockHash{2, 2});
        ASSERT_TRUE(got.has_value());
        EXPECT_NE(crc32c(*got), crc32c(data));
        t->faults().fail_next_gets(1);
        EXPECT_FALSE(t->get(BlockHash{2, 2}).has_value());
        EXPECT_TRUE(t->get(BlockHash{2, 2}).has_value());
    }
}

TEST(StorageTier, ClearDropsEverything) {
    TempDir d;
    for (auto& t : all_tiers(d, 100000)) {
        auto data = make_synthetic_payload(BlockHash{1, 1}, 32);
        for (uint64_t i = 1; i <= 5; ++i) t->put(BlockHash{9, i}, data, 100);
        EXPECT_EQ(t->block_count(), 5u);
        t->clear();
        EXPECT_EQ(t->block_count(), 0u);
        EXPECT_EQ(t->used_bytes(), 0u);
        EXPECT_FALSE(t->contains(BlockHash{9, 1}));
    }
}

TEST(StorageTier, MakeTierByKind) {
    TempDir d;
    TierConfig c;
    c.capacity_bytes = 10;
    c.kind = "simulated";
    EXPECT_EQ(make_tier(c)->id(), TierId::HBM);
    c.kind = "memory";
    EXPECT_EQ(make_tier(c)->id(), TierId::Host);
    c.kind = "remote_simulated";
    EXPECT_EQ(make_tier(c)->id(), TierId::Remote);
    c.kind = "filesystem";
    c.path = d.path / "x";
    EXPECT_EQ(make_tier(c)->id(), TierId::Disk);
    c.kind = "tape";
    EXPECT_THROW(make_tier(c), std::invalid_argument);
}

TEST(TierCostModel, TransferTime) {
    TierCostModel m{10.0, 1e9};
    EXPECT_DOUBLE_EQ(m.transfer_us(1'000'000), 10.0 + 1000.0);
}
