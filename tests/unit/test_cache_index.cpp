// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "stateflow/cache_index.hpp"
#include "test_util.hpp"

using namespace stateflow;
using namespace sftest;

namespace {
CacheEvent ev(EventType t, uint32_t w, const BlockHash& h, uint64_t seq, TierId tier = TierId::HBM, uint64_t gen = 0) {
    CacheEvent e;
    e.type = t;
    e.worker = WorkerId(w);
    e.hash = h;
    e.model_digest = kModel;
    e.token_count = 64;
    e.tier = tier;
    e.sequence = seq;
    e.generation = gen;
    return e;
}
}  // namespace

TEST(PrefixIndex, TracksWorkersAndTiersFromEvents) {
    PrefixCacheIndex idx;
    idx.apply(ev(EventType::BlockStored, 0, H(1), 1, TierId::HBM));
    idx.apply(ev(EventType::BlockStored, 1, H(1), 1, TierId::Host));
    auto locs = idx.locations(H(1));
    ASSERT_EQ(locs.size(), 2u);
    idx.apply(ev(EventType::BlockDemoted, 0, H(1), 2, TierId::Disk));
    for (auto& l : idx.locations(H(1)))
        if (l.worker == WorkerId(0)) EXPECT_EQ(l.tier, TierId::Disk);
    idx.apply(ev(EventType::BlockRemoved, 1, H(1), 2));
    EXPECT_EQ(idx.locations(H(1)).size(), 1u);
}

TEST(PrefixIndex, SpecPrefixScoringExample) {
    // Request B0..B4; A has B0..B3, B has B0..B1, C has B2..B4 (no usable prefix).
    PrefixCacheIndex idx;
    std::vector<BlockHash> req = {H(0), H(1), H(2), H(3), H(4)};
    uint64_t seq = 0;
    for (int i = 0; i < 4; ++i) idx.apply(ev(EventType::BlockStored, 0, req[i], ++seq));
    for (int i = 0; i < 2; ++i) idx.apply(ev(EventType::BlockStored, 1, req[i], ++seq));
    for (int i = 2; i < 5; ++i) idx.apply(ev(EventType::BlockStored, 2, req[i], ++seq));
    auto r = idx.query(req, kModel, 64);
    EXPECT_EQ(r.longest_blocks, 4u);
    EXPECT_EQ(r.longest_tokens, 256u);
    ASSERT_EQ(r.workers.size(), 2u);
    EXPECT_EQ(r.workers[0].worker, WorkerId(0));
    EXPECT_EQ(r.workers[0].blocks, 4u);
    EXPECT_EQ(r.workers[1].worker, WorkerId(1));
    EXPECT_EQ(r.workers[1].blocks, 2u);
    EXPECT_EQ(r.for_worker(WorkerId(2)), nullptr);
}

TEST(PrefixIndex, IncompatibleModelIsNotAMatch) {
    PrefixCacheIndex idx;
    idx.apply(ev(EventType::BlockStored, 0, H(1), 1));
    auto r = idx.query(std::vector<BlockHash>{H(1)}, BlockHash{9, 9}, 64);
    EXPECT_EQ(r.longest_blocks, 0u);
    EXPECT_EQ(r.incompatible_blocks, 1u);
}

TEST(PrefixIndex, StaleAndOutOfOrderEventsAreIgnored) {
    PrefixCacheIndex idx;
    idx.apply(ev(EventType::BlockStored, 0, H(1), 5));
    idx.apply(ev(EventType::BlockRemoved, 0, H(1), 7));
    // A delayed STORED with an older sequence must not resurrect the block.
    idx.apply(ev(EventType::BlockStored, 0, H(1), 6));
    EXPECT_FALSE(idx.contains(H(1)));
    EXPECT_EQ(idx.stats().stale_dropped, 1u);
    // Duplicate delivery is idempotent.
    idx.apply(ev(EventType::BlockStored, 0, H(2), 8));
    idx.apply(ev(EventType::BlockStored, 0, H(2), 8));
    EXPECT_EQ(idx.locations(H(2)).size(), 1u);
}

TEST(PrefixIndex, OldGenerationEventsDroppedAfterReset) {
    PrefixCacheIndex idx;
    idx.apply(ev(EventType::BlockStored, 0, H(1), 1, TierId::HBM, 0));
    idx.apply(ev(EventType::CacheReset, 0, {}, 2, TierId::HBM, 1));
    EXPECT_FALSE(idx.contains(H(1)));
    idx.apply(ev(EventType::BlockStored, 0, H(2), 3, TierId::HBM, 0));  // late, pre-reset
    EXPECT_FALSE(idx.contains(H(2)));
    idx.apply(ev(EventType::BlockStored, 0, H(3), 4, TierId::HBM, 1));
    EXPECT_TRUE(idx.contains(H(3)));
}

TEST(PrefixIndex, MissedResetDetectedByNewerGeneration) {
    PrefixCacheIndex idx;
    idx.apply(ev(EventType::BlockStored, 0, H(1), 1, TierId::HBM, 0));
    idx.apply(ev(EventType::BlockStored, 0, H(2), 9, TierId::HBM, 3));  // CACHE_RESET was lost
    EXPECT_FALSE(idx.contains(H(1)));
    EXPECT_TRUE(idx.contains(H(2)));
    EXPECT_EQ(idx.stats().generation_resyncs, 1u);
}

TEST(PrefixIndex, WorkerRemovalHidesItsBlocks) {
    PrefixCacheIndex idx;
    idx.apply(ev(EventType::BlockStored, 0, H(1), 1));
    idx.apply(ev(EventType::BlockStored, 1, H(1), 1));
    idx.apply(ev(EventType::WorkerRemoved, 0, {}, 2));
    EXPECT_FALSE(idx.worker_alive(WorkerId(0)));
    auto r = idx.query(std::vector<BlockHash>{H(1)}, kModel, 64);
    ASSERT_EQ(r.workers.size(), 1u);
    EXPECT_EQ(r.workers[0].worker, WorkerId(1));
    idx.apply(ev(EventType::BlockStored, 0, H(5), 3));  // dead worker: dropped
    EXPECT_FALSE(idx.contains(H(5)));
    idx.apply(ev(EventType::WorkerRegistered, 0, {}, 4));
    EXPECT_TRUE(idx.worker_alive(WorkerId(0)));
}

TEST(PrefixIndex, TransferringBlocksRemainAvailable) {
    PrefixCacheIndex idx;
    idx.apply(ev(EventType::BlockStored, 0, H(1), 1, TierId::Disk));
    idx.apply(ev(EventType::BlockTransferStarted, 0, H(1), 2, TierId::HBM));
    auto r = idx.query(std::vector<BlockHash>{H(1)}, kModel, 64);
    ASSERT_EQ(r.workers.size(), 1u);
    EXPECT_TRUE(r.workers[0].any_transferring);
    idx.apply(ev(EventType::BlockTransferFailed, 0, H(1), 3, TierId::Disk));
    auto locs = idx.locations(H(1));
    ASSERT_EQ(locs.size(), 1u);
    EXPECT_FALSE(locs[0].transferring);
    EXPECT_EQ(locs[0].tier, TierId::Disk);
}

TEST(PrefixIndex, ReconcileRepairsLostEvents) {
    TempDir d;
    PrefixCacheIndex idx;
    EventBus bus;
    bool drop = false;
    bus.subscribe([&](const CacheEvent& e) {
        if (!drop) idx.apply(e);
    });
    auto c = make_cache(d.path, 2, 2, 2, &bus);
    insert_chain(*c, 1, 3);
    EXPECT_TRUE(idx.diff(c->snapshot()).consistent());
    drop = true;  // lose everything from now on
    insert_chain(*c, 10, 3);
    c->remove(H(1));
    auto diff = idx.diff(c->snapshot());
    EXPECT_FALSE(diff.consistent());
    auto rep = idx.reconcile(c->snapshot());
    EXPECT_EQ(rep.added, diff.added);
    EXPECT_TRUE(idx.diff(c->snapshot()).consistent());
    EXPECT_FALSE(idx.contains(H(1)));
    EXPECT_TRUE(idx.contains(H(12)));
}

TEST(PrefixIndex, EndToEndWithCacheManagerEvents) {
    TempDir d;
    PrefixCacheIndex idx;
    EventBus bus;
    bus.subscribe([&](const CacheEvent& e) { idx.apply(e); });
    auto c0 = make_cache(d.path, 2, 4, 0, &bus, EvictionPolicyKind::LRU, WorkerId(0));
    auto c1 = make_cache(d.path, 2, 4, 0, &bus, EvictionPolicyKind::LRU, WorkerId(1));
    auto chain = insert_chain(*c0, 1, 4);  // two of these get demoted to host
    insert_chain(*c1, 1, 2);
    auto r = idx.query(chain, kModel, 64);
    ASSERT_EQ(r.workers.size(), 2u);
    EXPECT_EQ(r.workers[0].worker, WorkerId(0));
    EXPECT_EQ(r.workers[0].blocks, 4u);
    EXPECT_EQ(r.workers[0].tiers[0], TierId::Host);
    EXPECT_EQ(r.workers[0].tiers[3], TierId::HBM);
    EXPECT_TRUE(idx.diff(c0->snapshot()).consistent());
    EXPECT_TRUE(idx.diff(c1->snapshot()).consistent());
}
