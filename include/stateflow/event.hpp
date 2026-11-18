// SPDX-License-Identifier: Apache-2.0
// Cache events: the only way the global prefix index learns about cache state.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "stateflow/types.hpp"

namespace stateflow {

enum class EventType : uint8_t {
    BlockCreated,
    BlockStored,
    BlockPromoted,
    BlockDemoted,
    BlockRemoved,
    BlockTransferStarted,
    BlockTransferCompleted,
    BlockTransferFailed,
    WorkerRegistered,
    WorkerRemoved,
    CacheReset,
};
const char* to_string(EventType t);
std::optional<EventType> event_type_from_string(const std::string& s);

struct CacheEvent {
    EventType type = EventType::BlockCreated;
    WorkerId worker = kNoWorker;
    BlockHash hash{};          ///< empty for worker-level events
    BlockHash parent{};
    BlockHash model_digest{};
    TierId tier = TierId::HBM;         ///< tier after the event
    TierId source_tier = TierId::HBM;  ///< tier before the event (moves)
    uint32_t token_count = 0;
    uint64_t sequence = 0;     ///< per-worker monotonically increasing
    uint64_t generation = 0;   ///< bumps when a worker's cache is reset
    SimTimeUs timestamp = 0;
};

/// Receives events. Implementations must be thread-safe.
class EventSink {
public:
    virtual ~EventSink() = default;
    virtual void publish(const CacheEvent& e) = 0;
};

/// Fan-out bus with synchronous delivery to subscribers.
class EventBus final : public EventSink {
public:
    using Handler = std::function<void(const CacheEvent&)>;
    void subscribe(Handler h);
    void publish(const CacheEvent& e) override;
    [[nodiscard]] uint64_t published() const;

private:
    mutable std::mutex mu_;
    std::vector<Handler> handlers_;
    uint64_t published_ = 0;
};

/// Records events in memory (tests, replay).
class EventRecorder final : public EventSink {
public:
    void publish(const CacheEvent& e) override;
    [[nodiscard]] std::vector<CacheEvent> events() const;
    void clear();

private:
    mutable std::mutex mu_;
    std::vector<CacheEvent> events_;
};

/// Persistent event journal. Backed by SQLite when StateFlow is built with
/// SQLite support; otherwise a JSON-lines file. Only metadata is journaled:
/// never prompts or KV payloads.
class EventJournal final : public EventSink {
public:
    static std::unique_ptr<EventJournal> open(const std::string& path);
    ~EventJournal() override;
    void publish(const CacheEvent& e) override;
    void flush();
    /// Read every event back, in insertion order.
    static std::vector<CacheEvent> read_all(const std::string& path);
    static bool sqlite_available();

private:
    EventJournal() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace stateflow
