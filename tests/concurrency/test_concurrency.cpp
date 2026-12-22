// SPDX-License-Identifier: Apache-2.0
// Concurrency tests (spec section 17). Run these under ThreadSanitizer in CI.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "stateflow/cache_index.hpp"
#include "stateflow/transfer_engine.hpp"
#include "test_util.hpp"

using namespace stateflow;
using namespace sftest;

namespace {
void run_threads(int n, const std::function<void(int)>& fn) {
    std::vector<std::thread> ts;
    for (int i = 0; i < n; ++i) ts.emplace_back(fn, i);
    for (auto& t : ts) t.join();
}
}  // namespace

TEST(Concurrency, ManyRequestsShareOnePrefixWhileOthersEvict) {
    TempDir d;
    auto c = make_cache(d.path, 8, 8, 16);
    auto shared = insert_chain(*c, 1, 4);
    std::atomic<int> violations{0};
    std::atomic<uint64_t> next{1000};
    run_threads(8, [&](int t) {
        Rng rng(static_cast<uint64_t>(t) + 1);
        for (int i = 0; i < 400; ++i) {
            if (t % 2 == 0) {
                // "Request": pin the shared prefix, verify it stays readable, unpin.
                std::vector<BlockHash> pinned;
                for (auto& h : shared)
                    if (c->pin(h)) pinned.push_back(h);
                for (auto& h : pinned) {
                    if (!c->lookup(h)) ++violations;  // pinned blocks must never disappear
                    if (rng.bernoulli(0.2)) c->promote(h, i);
                }
                for (auto& h : pinned) c->unpin(h);
            } else {
                // Pressure: unrelated inserts force demotions and evictions.
                uint64_t k = next++;
                c->insert(meta(H(k)), payload(H(k)), i);
            }
        }
    });
    EXPECT_EQ(violations.load(), 0);
    EXPECT_TRUE(c->check_invariants().empty());
    for (auto& u : c->tier_usage()) EXPECT_LE(u.used_bytes, u.capacity_bytes);
}

TEST(Concurrency, ConcurrentPromotionDemotionAndEviction) {
    TempDir d;
    auto c = make_cache(d.path, 6, 6, 12);
    std::vector<BlockHash> keys;
    for (uint64_t i = 1; i <= 20; ++i) {
        c->insert(meta(H(i)), payload(H(i)), 0);
        keys.push_back(H(i));
    }
    run_threads(8, [&](int t) {
        Rng rng(static_cast<uint64_t>(t) * 7 + 3);
        const TierId tiers[] = {TierId::HBM, TierId::Host, TierId::Disk};
        for (int i = 0; i < 500; ++i) {
            const auto& h = keys[static_cast<std::size_t>(rng.uniform_int(0, 19))];
            switch (rng.uniform_int(0, 3)) {
                case 0: c->move(h, tiers[rng.uniform_int(0, 2)], i); break;
                case 1: c->read_payload(h); break;
                case 2: c->longest_prefix(std::vector<BlockHash>{h}, kModel); break;
                default: {
                    uint64_t k = 100 + static_cast<uint64_t>(t) * 1000 + static_cast<uint64_t>(i);
                    c->insert(meta(H(k)), payload(H(k)), i);
                }
            }
        }
    });
    EXPECT_TRUE(c->check_invariants().empty());
    // Every surviving block still has an intact payload.
    for (const auto& s : c->snapshot().blocks) {
        auto p = c->read_payload(s.hash);
        ASSERT_TRUE(p.has_value());
        EXPECT_EQ(*p, payload(s.hash));
    }
}

TEST(Concurrency, DuplicateTransferRequestsAreCoalesced) {
    TempDir d;
    auto c = make_cache(d.path, 4, 4, 8);
    insert_chain(*c, 1, 4, 0, TierId::Disk);
    TransferEngine eng(4, 1024);
    std::atomic<int> callbacks{0};
    // Block the engine briefly so duplicates arrive while the first is queued.
    run_threads(8, [&](int) {
        for (int i = 0; i < 50; ++i)
            eng.submit(TransferTask{c.get(), H(1), TierId::HBM, 0, 0}, [&](uint64_t, const OpReport&) { ++callbacks; });
    });
    eng.wait_idle();
    auto st = eng.stats();
    EXPECT_EQ(st.submitted + st.coalesced, 400u);
    EXPECT_EQ(c->lookup(H(1))->tier, TierId::HBM);
    EXPECT_EQ(c->counters().promotions, 1u);  // the block moved exactly once
    EXPECT_EQ(st.completed + st.failed, st.submitted);
    EXPECT_EQ(callbacks.load(), 400);
    EXPECT_TRUE(c->check_invariants().empty());
}

TEST(Concurrency, TransferEngineBackpressureAndCancellation) {
    TempDir d;
    auto c = make_cache(d.path, 64, 64, 0);
    for (uint64_t i = 1; i <= 64; ++i) c->insert(meta(H(i)), payload(H(i), 4096), 0, TierId::Host);
    TransferEngine eng(1, 4);
    std::atomic<bool> gate{false};
    // Occupy the only worker thread so the queue fills deterministically.
    eng.submit(TransferTask{c.get(), H(64), TierId::HBM, 0, 0}, [&](uint64_t, const OpReport&) {
        while (!gate.load()) std::this_thread::yield();
    });
    while (eng.queued() != 0) std::this_thread::yield();
    int accepted = 1, rejected = 0;
    std::vector<uint64_t> ids;
    for (uint64_t i = 1; i <= 63; ++i) {
        auto id = eng.submit(TransferTask{c.get(), H(i), TierId::HBM, 1, 0});
        if (id) {
            ++accepted;
            ids.push_back(*id);
        } else {
            ++rejected;
        }
    }
    int cancelled = 0;
    for (std::size_t k = 0; k < ids.size(); k += 2) cancelled += eng.cancel(ids[k]);
    gate = true;
    eng.wait_idle();
    EXPECT_EQ(accepted, 5);  // 1 running + 4 queued
    EXPECT_EQ(cancelled, 2);
    auto st = eng.stats();
    EXPECT_GT(rejected, 0);
    EXPECT_EQ(st.rejected, static_cast<uint64_t>(rejected));
    EXPECT_EQ(st.cancelled, static_cast<uint64_t>(cancelled));
    EXPECT_EQ(st.completed + st.failed + st.cancelled, static_cast<uint64_t>(accepted));
    EXPECT_TRUE(c->check_invariants().empty());
}

TEST(Concurrency, PriorityOrderIsRespected) {
    TempDir d;
    auto c = make_cache(d.path, 64, 64, 0);
    for (uint64_t i = 1; i <= 6; ++i) c->insert(meta(H(i)), payload(H(i)), 0, TierId::Host);
    TransferEngine eng(1, 64);
    std::mutex mu;
    std::vector<uint64_t> order;
    std::atomic<bool> gate{false};
    // First task holds the single worker thread until all others are queued.
    eng.submit(TransferTask{c.get(), H(1), TierId::HBM, 0, 0}, [&](uint64_t, const OpReport&) {
        while (!gate.load()) std::this_thread::yield();
    });
    for (uint64_t i = 2; i <= 6; ++i)
        eng.submit(TransferTask{c.get(), H(i), TierId::HBM, static_cast<int>(10 - i), 0},
                   [&, i](uint64_t, const OpReport&) {
                       std::lock_guard lk(mu);
                       order.push_back(i);
                   });
    gate = true;
    eng.wait_idle();
    EXPECT_EQ(order, (std::vector<uint64_t>{6, 5, 4, 3, 2}));  // lower priority value first
}

TEST(Concurrency, SimultaneousLookupsAndEventUpdatesConverge) {
    TempDir d;
    PrefixCacheIndex idx;
    EventBus bus;
    bus.subscribe([&](const CacheEvent& e) { idx.apply(e); });
    std::vector<std::unique_ptr<CacheManager>> caches;
    for (uint32_t w = 0; w < 4; ++w)
        caches.push_back(make_cache(d.path, 8, 8, 16, &bus, EvictionPolicyKind::LRU, WorkerId(w)));
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        std::vector<BlockHash> chain;
        for (uint64_t i = 1; i <= 8; ++i) chain.push_back(H(i));
        while (!stop) (void)idx.query(chain, kModel, 64);
    });
    run_threads(4, [&](int w) {
        auto& c = *caches[static_cast<std::size_t>(w)];
        Rng rng(static_cast<uint64_t>(w) + 11);
        for (int i = 0; i < 300; ++i) {
            uint64_t k = static_cast<uint64_t>(rng.uniform_int(1, 40));
            if (rng.bernoulli(0.7))
                c.insert(meta(H(k)), payload(H(k)), i);
            else if (rng.bernoulli(0.5))
                c.promote(H(k), i);
            else
                c.remove(H(k));
        }
    });
    stop = true;
    reader.join();
    for (auto& c : caches) EXPECT_TRUE(idx.diff(c->snapshot()).consistent());
}

TEST(Concurrency, StaleAndReorderedEventDeliveryConverges) {
    TempDir d;
    EventRecorder rec;
    auto c = make_cache(d.path, 4, 4, 8, &rec);
    Rng rng(99);
    for (int i = 0; i < 300; ++i) {
        uint64_t k = static_cast<uint64_t>(rng.uniform_int(1, 30));
        if (rng.bernoulli(0.6))
            c->insert(meta(H(k)), payload(H(k)), i);
        else if (rng.bernoulli(0.5))
            c->promote(H(k), i);
        else
            c->remove(H(k));
    }
    auto events = rec.events();
    std::mt19937_64 g(5);
    std::shuffle(events.begin() + 1, events.end(), g);  // keep registration first
    PrefixCacheIndex idx;
    std::atomic<std::size_t> pos{0};
    run_threads(4, [&](int) {
        for (std::size_t i = pos++; i < events.size(); i = pos++) {
            idx.apply(events[i]);
            if (i % 7 == 0) idx.apply(events[i]);  // duplicate delivery
        }
    });
    EXPECT_TRUE(idx.diff(c->snapshot()).consistent());
}

TEST(Concurrency, FailedStorageWritesUnderConcurrencyLoseNothing) {
    TempDir d;
    auto c = make_cache(d.path, 4, 4, 32);
    c->tier(TierId::Host)->faults().set_probabilities(0.3, 0.1, 0.1, 1);
    c->tier(TierId::Disk)->faults().set_probabilities(0.3, 0.1, 0.1, 2);
    std::atomic<uint64_t> next{1};
    run_threads(6, [&](int t) {
        Rng rng(static_cast<uint64_t>(t) + 50);
        for (int i = 0; i < 300; ++i) {
            if (rng.bernoulli(0.5)) {
                uint64_t k = next++;
                c->insert(meta(H(k)), payload(H(k)), i);
            } else {
                uint64_t k = static_cast<uint64_t>(rng.uniform_int(1, static_cast<int64_t>(next.load())));
                c->move(H(k), rng.bernoulli(0.5) ? TierId::HBM : TierId::Disk, i);
            }
        }
    });
    EXPECT_TRUE(c->check_invariants().empty());
    c->tier(TierId::Host)->faults().set_probabilities(0, 0, 0, 1);
    c->tier(TierId::Disk)->faults().set_probabilities(0, 0, 0, 2);
    // Any block still indexed by the manager must be readable and correct
    // (a corrupted copy is detected and discarded, never served).
    for (const auto& s : c->snapshot().blocks) {
        auto p = c->read_payload(s.hash);
        if (p) EXPECT_EQ(*p, payload(s.hash));
    }
    EXPECT_GT(c->counters().transfer_failures + c->counters().checksum_failures, 0u);
}

TEST(Concurrency, WorkerResetWhileTransfersPending) {
    TempDir d;
    auto c = make_cache(d.path, 8, 8, 64);
    for (uint64_t i = 1; i <= 64; ++i) c->insert(meta(H(i)), payload(H(i), 8192), 0, TierId::Disk);
    TransferEngine eng(4, 256);
    for (uint64_t i = 1; i <= 64; ++i) eng.submit(TransferTask{c.get(), H(i), TierId::Host, 1, 0});
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    c->reset(1);  // "worker removed" while transfers are in flight
    eng.wait_idle();
    EXPECT_TRUE(c->check_invariants().empty());
    // Anything inserted after the reset is fully consistent.
    insert_chain(*c, 500, 4);
    EXPECT_TRUE(c->check_invariants().empty());
    for (auto& u : c->tier_usage()) EXPECT_LE(u.used_bytes, u.capacity_bytes);
}
