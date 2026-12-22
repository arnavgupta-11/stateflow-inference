// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "stateflow/cache_manager.hpp"
#include "test_util.hpp"

using namespace stateflow;
using namespace sftest;

TEST(CacheManager, InsertLookupAndChecksum) {
    TempDir d;
    auto c = make_cache(d.path, 4, 4, 4);
    auto data = payload(H(1));
    auto rep = c->insert(meta(H(1)), data, 5);
    EXPECT_EQ(rep.status, CacheStatus::Ok);
    EXPECT_EQ(rep.tier, TierId::HBM);
    auto v = c->lookup(H(1));
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(v->meta.checksum, crc32c(data));
    EXPECT_EQ(v->state, BlockLifecycle::Resident);
    EXPECT_EQ(v->state_string(), "RESIDENT_T0");
    EXPECT_EQ(v->meta.created_at, 5);
    EXPECT_TRUE(c->contains_available(H(1)));
    EXPECT_EQ(c->insert(meta(H(1)), data, 6).status, CacheStatus::AlreadyPresent);
    EXPECT_EQ(c->counters().duplicate_inserts, 1u);
    EXPECT_TRUE(c->check_invariants().empty());
}

TEST(CacheManager, CapacityPressureDemotesThroughTiers) {
    TempDir d;
    auto c = make_cache(d.path, 2, 2, 2);
    for (uint64_t i = 1; i <= 6; ++i)
        EXPECT_EQ(c->insert(meta(H(i)), payload(H(i)), static_cast<SimTimeUs>(i)).status, CacheStatus::Ok);
    // LRU: oldest blocks were pushed down HBM -> host -> disk.
    EXPECT_EQ(c->lookup(H(6))->tier, TierId::HBM);
    EXPECT_EQ(c->lookup(H(5))->tier, TierId::HBM);
    EXPECT_EQ(c->lookup(H(4))->tier, TierId::Host);
    EXPECT_EQ(c->lookup(H(3))->tier, TierId::Host);
    EXPECT_EQ(c->lookup(H(2))->tier, TierId::Disk);
    EXPECT_EQ(c->lookup(H(1))->tier, TierId::Disk);
    EXPECT_GE(c->counters().demotions, 6u);
    EXPECT_EQ(c->counters().evictions, 0u);
    // One more block: the last tier must evict.
    c->insert(meta(H(7)), payload(H(7)), 7);
    EXPECT_EQ(c->counters().evictions, 1u);
    EXPECT_FALSE(c->lookup(H(1)).has_value());
    EXPECT_TRUE(c->check_invariants().empty());
    for (auto& u : c->tier_usage()) EXPECT_LE(u.used_bytes, u.capacity_bytes);
}

TEST(CacheManager, PromotionRestoresBlockAndPayload) {
    TempDir d;
    auto c = make_cache(d.path, 1, 1, 4);
    auto data1 = payload(H(1));
    c->insert(meta(H(1)), data1, 1);
    c->insert(meta(H(2)), payload(H(2)), 2);
    c->insert(meta(H(3)), payload(H(3)), 3);
    ASSERT_EQ(c->lookup(H(1))->tier, TierId::Disk);
    auto rep = c->promote(H(1), 4);
    EXPECT_EQ(rep.status, CacheStatus::Ok);
    EXPECT_EQ(c->lookup(H(1))->tier, TierId::HBM);
    EXPECT_GT(rep.modeled_us, 0.0);
    EXPECT_EQ(*c->read_payload(H(1)), data1);
    EXPECT_EQ(c->counters().promotions, 1u);
    EXPECT_TRUE(c->check_invariants().empty());
}

TEST(CacheManager, PinnedBlocksAreNeverEvictedOrDemoted) {
    TempDir d;
    auto c = make_cache(d.path, 2, 0, 0);  // HBM only: pressure means eviction
    c->insert(meta(H(1)), payload(H(1)), 1);
    c->insert(meta(H(2)), payload(H(2)), 2);
    ASSERT_TRUE(c->pin(H(1)));
    ASSERT_TRUE(c->pin(H(2)));
    auto rep = c->insert(meta(H(3)), payload(H(3)), 3);
    EXPECT_EQ(rep.status, CacheStatus::NoCapacity);
    EXPECT_TRUE(c->contains_available(H(1)));
    EXPECT_TRUE(c->contains_available(H(2)));
    c->unpin(H(1));
    EXPECT_EQ(c->insert(meta(H(3)), payload(H(3)), 4).status, CacheStatus::Ok);
    EXPECT_FALSE(c->lookup(H(1)).has_value());  // the unpinned one went
    EXPECT_TRUE(c->contains_available(H(2)));
}

TEST(CacheManager, PinnedBlockCannotBeExplicitlyDemoted) {
    TempDir d;
    auto c = make_cache(d.path, 2, 2, 0);
    c->insert(meta(H(1)), payload(H(1)), 1);
    c->pin(H(1));
    EXPECT_EQ(c->move(H(1), TierId::Host, 2).status, CacheStatus::Busy);
    c->unpin(H(1));
    EXPECT_EQ(c->move(H(1), TierId::Host, 2).status, CacheStatus::Ok);
}

TEST(CacheManager, FailedTransferKeepsSourceCopy) {
    TempDir d;
    auto c = make_cache(d.path, 2, 2, 2);
    auto data = payload(H(1));
    c->insert(meta(H(1)), data, 1);
    c->tier(TierId::Host)->faults().fail_next_puts(1);
    auto rep = c->move(H(1), TierId::Host, 2);
    EXPECT_EQ(rep.status, CacheStatus::DestWriteFailed);
    auto v = c->lookup(H(1));
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(v->tier, TierId::HBM);
    EXPECT_EQ(v->state, BlockLifecycle::Resident);
    EXPECT_EQ(*c->read_payload(H(1)), data);
    EXPECT_EQ(c->counters().transfer_failures, 1u);
    EXPECT_TRUE(c->check_invariants().empty());
}

TEST(CacheManager, CorruptDestinationIsDetectedAndSourceKept) {
    TempDir d;
    auto c = make_cache(d.path, 2, 2, 2);
    c->insert(meta(H(1)), payload(H(1)), 1);
    c->tier(TierId::Disk)->faults().corrupt_next_puts(1);
    auto rep = c->move(H(1), TierId::Disk, 2);
    EXPECT_EQ(rep.status, CacheStatus::ChecksumMismatch);
    EXPECT_EQ(c->lookup(H(1))->tier, TierId::HBM);
    EXPECT_FALSE(c->tier(TierId::Disk)->contains(H(1)));
    EXPECT_EQ(c->counters().checksum_failures, 1u);
}

TEST(CacheManager, CorruptOnlyCopyIsDiscarded) {
    TempDir d;
    auto c = make_cache(d.path, 1, 2, 0);
    c->insert(meta(H(1)), payload(H(1)), 1);
    // Corrupt the host copy *after* a verified demotion by poisoning the next
    // put but disabling write verification is not possible here, so corrupt
    // directly through the tier and then try to read.
    c->move(H(1), TierId::Host, 2);
    auto* host = c->tier(TierId::Host);
    auto bytes = *host->get(H(1));
    bytes[0] ^= std::byte{0xFF};
    host->remove(H(1));
    host->put(H(1), bytes, kBlockBytes);
    auto rep = c->promote(H(1), 3);
    EXPECT_EQ(rep.status, CacheStatus::SourceCorrupt);
    EXPECT_FALSE(c->lookup(H(1)).has_value());
    EXPECT_EQ(c->counters().checksum_failures, 1u);
}

TEST(CacheManager, ReadPayloadDetectsCorruption) {
    TempDir d;
    auto c = make_cache(d.path, 2, 0, 0);
    c->insert(meta(H(1)), payload(H(1)), 1);
    auto* hbm = c->tier(TierId::HBM);
    auto bytes = *hbm->get(H(1));
    bytes[5] ^= std::byte{0x10};
    hbm->remove(H(1));
    hbm->put(H(1), bytes, kBlockBytes);
    OpReport rep;
    EXPECT_FALSE(c->read_payload(H(1), &rep).has_value());
    EXPECT_EQ(rep.status, CacheStatus::SourceCorrupt);
    EXPECT_FALSE(c->contains_available(H(1)));
}

TEST(CacheManager, LongestPrefixRequiresContiguityAndModel) {
    TempDir d;
    auto c = make_cache(d.path, 10, 0, 0);
    auto chain = insert_chain(*c, 1, 4);
    EXPECT_EQ(c->longest_prefix(chain, kModel), 4u);
    std::vector<BlockHash> req = {chain[0], chain[1], H(99), chain[3]};
    EXPECT_EQ(c->longest_prefix(req, kModel), 2u);
    EXPECT_EQ(c->longest_prefix(chain, BlockHash{7, 7}), 0u);  // incompatible model
    c->remove(chain[0]);
    EXPECT_EQ(c->longest_prefix(chain, kModel), 0u);  // later blocks unusable without the first
}

TEST(CacheManager, RemoveWhileBusyIsDeferred) {
    TempDir d;
    auto c = make_cache(d.path, 4, 0, 0);
    c->insert(meta(H(1)), payload(H(1)), 1);
    c->pin(H(1));
    EXPECT_EQ(c->remove(H(1)), CacheStatus::Busy);
    EXPECT_TRUE(c->lookup(H(1))->pending_delete);
    EXPECT_FALSE(c->contains_available(H(1)));  // no new users
    c->unpin(H(1));
    EXPECT_FALSE(c->lookup(H(1)).has_value());
}

TEST(CacheManager, TenantDeletionAndExpiry) {
    TempDir d;
    auto c = make_cache(d.path, 10, 0, 0);
    c->insert(meta(H(1), {}, 0, "a"), payload(H(1)), 0);
    c->insert(meta(H(2), {}, 0, "a"), payload(H(2)), 0);
    c->insert(meta(H(3), {}, 0, "b"), payload(H(3)), 100);
    EXPECT_EQ(c->remove_tenant("a"), 2u);
    EXPECT_EQ(c->block_count(), 1u);
    EXPECT_EQ(c->expire(1000, 2000), 0u);
    EXPECT_EQ(c->expire(5000, 2000), 1u);
    EXPECT_EQ(c->block_count(), 0u);
}

TEST(CacheManager, InsertFallsBackToSlowerTierWhenFastTierPinned) {
    TempDir d;
    auto c = make_cache(d.path, 1, 2, 0);
    c->insert(meta(H(1)), payload(H(1)), 1);
    c->pin(H(1));
    auto rep = c->insert(meta(H(2)), payload(H(2)), 2);
    EXPECT_EQ(rep.status, CacheStatus::Ok);
    EXPECT_EQ(rep.tier, TierId::Host);
}

TEST(CacheManager, ResetClearsEverythingAndBumpsGeneration) {
    TempDir d;
    EventRecorder rec;
    auto c = make_cache(d.path, 2, 2, 2, &rec);
    insert_chain(*c, 1, 5);
    auto g0 = c->snapshot().generation;
    c->reset(10);
    EXPECT_EQ(c->block_count(), 0u);
    EXPECT_EQ(c->snapshot().generation, g0 + 1);
    for (auto& u : c->tier_usage()) EXPECT_EQ(u.used_bytes, 0u);
    auto evs = rec.events();
    EXPECT_EQ(evs.front().type, EventType::WorkerRegistered);
    EXPECT_EQ(evs.back().type, EventType::CacheReset);
}

TEST(CacheManager, EventsHaveIncreasingSequenceNumbers) {
    TempDir d;
    EventRecorder rec;
    auto c = make_cache(d.path, 1, 1, 1, &rec);
    insert_chain(*c, 1, 3);
    c->promote(H(1), 5);
    auto evs = rec.events();
    ASSERT_GT(evs.size(), 5u);
    for (std::size_t i = 1; i < evs.size(); ++i) EXPECT_GT(evs[i].sequence, evs[i - 1].sequence);
    int stored = 0, demoted = 0, promoted = 0;
    for (auto& e : evs) {
        stored += e.type == EventType::BlockStored;
        demoted += e.type == EventType::BlockDemoted;
        promoted += e.type == EventType::BlockPromoted;
    }
    EXPECT_EQ(stored, 3);
    EXPECT_GE(demoted, 2);
    EXPECT_EQ(promoted, 1);
}

TEST(CacheManager, SnapshotIsSortedAndComplete) {
    TempDir d;
    auto c = make_cache(d.path, 2, 2, 2);
    insert_chain(*c, 1, 5);
    auto s = c->snapshot();
    EXPECT_EQ(s.blocks.size(), 5u);
    for (std::size_t i = 1; i < s.blocks.size(); ++i) EXPECT_LT(s.blocks[i - 1].hash, s.blocks[i].hash);
}

TEST(CacheManager, MoveErrors) {
    TempDir d;
    auto c = make_cache(d.path, 2, 0, 0);
    EXPECT_EQ(c->move(H(1), TierId::HBM, 0).status, CacheStatus::NotFound);
    c->insert(meta(H(1)), payload(H(1)), 0);
    EXPECT_EQ(c->move(H(1), TierId::Disk, 0).status, CacheStatus::InvalidTier);
    EXPECT_EQ(c->move(H(1), TierId::HBM, 0).status, CacheStatus::Ok);  // no-op
}

TEST(CacheManager, NoOffloadModeEvictsInsteadOfDemoting) {
    TempDir d;
    std::vector<std::unique_ptr<StorageTier>> tiers;
    TierConfig a;
    a.capacity_bytes = 2 * kBlockBytes;
    tiers.push_back(std::make_unique<SimulatedHBMTier>(a));
    tiers.push_back(std::make_unique<HostMemoryTier>(a));
    CacheManagerConfig cfg;
    cfg.allow_offload = false;
    CacheManager c(cfg, std::move(tiers));
    for (uint64_t i = 1; i <= 3; ++i) c.insert(meta(H(i)), payload(H(i)), static_cast<SimTimeUs>(i));
    EXPECT_EQ(c.counters().demotions, 0u);
    EXPECT_EQ(c.counters().evictions, 1u);
}

TEST(CacheManager, PrefixAwareEvictionKeepsChainsUsable) {
    // A long chain plus unrelated single blocks; under pressure the chain's
    // ancestors must survive so the chain remains a usable prefix.
    TempDir d;
    auto c = make_cache(d.path, 8, 0, 0, nullptr, EvictionPolicyKind::PrefixAware);
    auto chain = insert_chain(*c, 1, 5, 0);
    for (uint64_t i = 100; i < 110; ++i) c->insert(meta(H(i)), payload(H(i)), static_cast<SimTimeUs>(i));
    std::size_t usable = c->peek_longest_prefix(chain, kModel);
    // Whatever was evicted, the surviving chain blocks form a contiguous prefix.
    std::size_t present = 0;
    for (auto& h : chain) present += c->contains_available(h);
    EXPECT_EQ(usable, present);
    EXPECT_GE(usable, 1u);
}

TEST(CacheManager, ReinsertingARecomputedBlockRefreshesItIntoTheFastTier) {
    TempDir d;
    auto c = make_cache(d.path, 2, 2, 4);
    insert_chain(*c, 1, 6);  // H(1), H(2) end up on disk
    ASSERT_EQ(c->lookup(H(1))->tier, TierId::Disk);
    auto rep = c->insert(meta(H(1)), payload(H(1)), 10);
    EXPECT_EQ(rep.status, CacheStatus::AlreadyPresent);
    EXPECT_EQ(rep.tier, TierId::HBM);
    EXPECT_EQ(c->lookup(H(1))->tier, TierId::HBM);
    EXPECT_FALSE(c->tier(TierId::Disk)->contains(H(1)));
    EXPECT_EQ(c->counters().refreshes, 1u);
    EXPECT_EQ(c->counters().promotions, 0u);  // no read from the slow tier
    EXPECT_TRUE(c->check_invariants().empty());
    // A pinned block or a mismatching payload is left where it is.
    c->pin(H(2));
    c->insert(meta(H(2)), payload(H(2)), 11);
    EXPECT_EQ(c->lookup(H(2))->tier, TierId::Disk);
}
