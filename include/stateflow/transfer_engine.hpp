// SPDX-License-Identifier: Apache-2.0
// Asynchronous transfer engine: a bounded, prioritized task queue served by a
// worker-thread pool. Duplicate requests for the same (cache, block, tier)
// are coalesced; a full queue applies backpressure; queued tasks can be
// cancelled safely (running tasks always complete their protocol).
#pragma once

#include <deque>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "stateflow/cache_manager.hpp"

namespace stateflow {

struct TransferTask {
    CacheManager* cache = nullptr;
    BlockHash hash{};
    TierId to = TierId::HBM;
    int priority = 1;          ///< lower = more urgent (0 = request on critical path)
    SimTimeUs now = 0;
};

using TransferCallback = std::function<void(uint64_t task_id, const OpReport&)>;

struct TransferEngineStats {
    uint64_t submitted = 0, coalesced = 0, rejected = 0, cancelled = 0;
    uint64_t completed = 0, failed = 0;
    uint64_t queue_high_water = 0;
    uint64_t total_queue_wait_ns = 0;
};

class TransferEngine {
public:
    TransferEngine(std::size_t threads, std::size_t max_queue);
    ~TransferEngine();
    TransferEngine(const TransferEngine&) = delete;
    TransferEngine& operator=(const TransferEngine&) = delete;

    /// Returns the task id, or nullopt under backpressure (queue full).
    std::optional<uint64_t> submit(const TransferTask& task, TransferCallback cb = {});
    /// Cancel a queued (not yet started) task. Returns true if cancelled.
    bool cancel(uint64_t id);
    /// Block until no task is queued or running.
    void wait_idle();
    void shutdown();
    [[nodiscard]] TransferEngineStats stats() const;
    [[nodiscard]] std::size_t queued() const;

private:
    struct Pending {
        uint64_t id;
        TransferTask task;
        std::vector<TransferCallback> callbacks;
        std::chrono::steady_clock::time_point enqueued;
    };
    using Key = std::tuple<const CacheManager*, BlockHash, TierId>;
    void run();

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
    std::map<std::pair<int, uint64_t>, Pending> queue_;  // (priority, id) -> task
    std::map<Key, uint64_t> inflight_;                   // queued or running
    std::map<uint64_t, std::vector<TransferCallback>*> running_callbacks_;
    std::size_t max_queue_;
    std::size_t running_ = 0;
    uint64_t next_id_ = 1;
    bool stop_ = false;
    TransferEngineStats stats_;
    std::vector<std::thread> threads_;
};

}  // namespace stateflow
