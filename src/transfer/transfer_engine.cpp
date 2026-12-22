// SPDX-License-Identifier: Apache-2.0
#include "stateflow/transfer_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace stateflow {

TransferEngine::TransferEngine(std::size_t threads, std::size_t max_queue) : max_queue_(max_queue) {
    if (threads == 0) threads = 1;
    for (std::size_t i = 0; i < threads; ++i) threads_.emplace_back([this] { run(); });
}

TransferEngine::~TransferEngine() {
    shutdown();
}

void TransferEngine::shutdown() {
    {
        std::lock_guard lk(mu_);
        if (stop_ && threads_.empty()) return;
        stop_ = true;
        // Drop queued work: callers are told via the cancelled counter.
        stats_.cancelled += queue_.size();
        for (auto& [_, p] : queue_) inflight_.erase(Key{p.task.cache, p.task.hash, p.task.to});
        queue_.clear();
    }
    cv_.notify_all();
    for (auto& t : threads_)
        if (t.joinable()) t.join();
    threads_.clear();
    idle_cv_.notify_all();
}

std::optional<uint64_t> TransferEngine::submit(const TransferTask& task, TransferCallback cb) {
    std::lock_guard lk(mu_);
    if (stop_) return std::nullopt;
    Key key{task.cache, task.hash, task.to};
    if (auto it = inflight_.find(key); it != inflight_.end()) {
        // Coalesce: attach to the existing task (queued or running).
        ++stats_.coalesced;
        for (auto& [k, p] : queue_) {
            if (p.id == it->second) {
                if (cb) p.callbacks.push_back(std::move(cb));
                return it->second;
            }
        }
        if (auto r = running_callbacks_.find(it->second); r != running_callbacks_.end() && cb)
            r->second->push_back(std::move(cb));
        return it->second;
    }
    if (queue_.size() >= max_queue_) {
        ++stats_.rejected;
        return std::nullopt;
    }
    uint64_t id = next_id_++;
    Pending p{id, task, {}, std::chrono::steady_clock::now()};
    if (cb) p.callbacks.push_back(std::move(cb));
    queue_.emplace(std::make_pair(task.priority, id), std::move(p));
    inflight_[key] = id;
    ++stats_.submitted;
    stats_.queue_high_water = std::max<uint64_t>(stats_.queue_high_water, queue_.size());
    cv_.notify_one();
    return id;
}

bool TransferEngine::cancel(uint64_t id) {
    std::lock_guard lk(mu_);
    for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        if (it->second.id == id) {
            inflight_.erase(Key{it->second.task.cache, it->second.task.hash, it->second.task.to});
            queue_.erase(it);
            ++stats_.cancelled;
            if (queue_.empty() && running_ == 0) idle_cv_.notify_all();
            return true;
        }
    }
    return false;
}

void TransferEngine::wait_idle() {
    std::unique_lock lk(mu_);
    idle_cv_.wait(lk, [&] { return queue_.empty() && running_ == 0; });
}

TransferEngineStats TransferEngine::stats() const {
    std::lock_guard lk(mu_);
    return stats_;
}

std::size_t TransferEngine::queued() const {
    std::lock_guard lk(mu_);
    return queue_.size();
}

void TransferEngine::run() {
    while (true) {
        Pending p;
        std::vector<TransferCallback> callbacks;
        {
            std::unique_lock lk(mu_);
            cv_.wait(lk, [&] { return stop_ || !queue_.empty(); });
            if (stop_ && queue_.empty()) return;
            auto it = queue_.begin();
            p = std::move(it->second);
            queue_.erase(it);
            ++running_;
            callbacks = std::move(p.callbacks);
            running_callbacks_[p.id] = &callbacks;
            stats_.total_queue_wait_ns += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - p.enqueued)
                    .count());
        }
        OpReport rep = p.task.cache->move(p.task.hash, p.task.to, p.task.now);
        {
            std::lock_guard lk(mu_);
            running_callbacks_.erase(p.id);
            inflight_.erase(Key{p.task.cache, p.task.hash, p.task.to});
            if (rep.status == CacheStatus::Ok)
                ++stats_.completed;
            else
                ++stats_.failed;
        }
        for (auto& cb : callbacks)
            if (cb) cb(p.id, rep);
        {
            std::lock_guard lk(mu_);
            --running_;
            if (queue_.empty() && running_ == 0) idle_cv_.notify_all();
        }
    }
}

}  // namespace stateflow
