// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "stateflow/cache_index.hpp"
#include "stateflow/event.hpp"
#include "test_util.hpp"

using namespace stateflow;
using namespace sftest;

namespace {
void journal_roundtrip(const std::string& path) {
    PrefixCacheIndex live;
    {
        auto journal = EventJournal::open(path);
        EventBus bus;
        bus.subscribe([&](const CacheEvent& e) {
            live.apply(e);
            journal->publish(e);
        });
        TempDir d;
        auto c = make_cache(d.path, 2, 2, 2, &bus);
        insert_chain(*c, 1, 5);
        c->promote(H(1), 9);
        c->remove(H(5));
        journal->flush();
    }
    auto events = EventJournal::read_all(path);
    ASSERT_GT(events.size(), 10u);
    EXPECT_EQ(events.front().type, EventType::WorkerRegistered);
    // Event replay rebuilds an identical index.
    PrefixCacheIndex replayed;
    for (const auto& e : events) replayed.apply(e);
    EXPECT_EQ(replayed.size(), live.size());
    for (uint64_t i = 1; i <= 5; ++i) EXPECT_EQ(replayed.contains(H(i)), live.contains(H(i)));
}
}  // namespace

TEST(EventJournal, JsonLinesRoundTripAndReplay) {
    TempDir d;
    journal_roundtrip((d.path / "events.jsonl").string());
}

TEST(EventJournal, SqliteRoundTripAndReplay) {
    if (!EventJournal::sqlite_available()) return;  // built without SQLite
    TempDir d;
    journal_roundtrip((d.path / "events.db").string());
}

TEST(EventJournal, EventTypeNames) {
    for (int i = 0; i <= static_cast<int>(EventType::CacheReset); ++i) {
        auto t = static_cast<EventType>(i);
        EXPECT_EQ(*event_type_from_string(to_string(t)), t);
    }
    EXPECT_EQ(std::string(to_string(EventType::BlockTransferFailed)), "BLOCK_TRANSFER_FAILED");
}

TEST(EventBus, FansOutToAllSubscribers) {
    EventBus bus;
    int a = 0, b = 0;
    bus.subscribe([&](const CacheEvent&) { ++a; });
    bus.subscribe([&](const CacheEvent&) { ++b; });
    bus.publish(CacheEvent{});
    bus.publish(CacheEvent{});
    EXPECT_EQ(a, 2);
    EXPECT_EQ(b, 2);
    EXPECT_EQ(bus.published(), 2u);
}
