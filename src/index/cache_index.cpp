// SPDX-License-Identifier: Apache-2.0
#include "stateflow/cache_index.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace stateflow {

BlockLocation* PrefixCacheIndex::loc_locked(Record& r, WorkerId w) {
    for (auto& l : r.locs)
        if (l.worker == w) return &l;
    return nullptr;
}

void PrefixCacheIndex::purge_worker_locked(WorkerId w) {
    for (auto it = records_.begin(); it != records_.end();) {
        auto& locs = it->second.locs;
        locs.erase(std::remove_if(locs.begin(), locs.end(), [&](const BlockLocation& l) { return l.worker == w; }),
                   locs.end());
        if (locs.empty())
            it = records_.erase(it);
        else
            ++it;
    }
}

void PrefixCacheIndex::apply(const CacheEvent& e) {
    std::lock_guard lk(mu_);
    auto [wit, inserted] = workers_.try_emplace(e.worker);
    WorkerState& ws = wit->second;
    if (inserted) ws.generation = e.generation;

    switch (e.type) {
        case EventType::WorkerRegistered:
            ws.alive = true;
            if (e.generation > ws.generation) {
                purge_worker_locked(e.worker);
                ws.generation = e.generation;
            }
            ++stats_.events_applied;
            return;
        case EventType::WorkerRemoved:
            ws.alive = false;
            purge_worker_locked(e.worker);
            ++stats_.events_applied;
            return;
        case EventType::CacheReset:
            if (e.generation < ws.generation) {
                ++stats_.stale_dropped;
                return;
            }
            purge_worker_locked(e.worker);
            ws.generation = e.generation;
            ws.last_sequence = std::max(ws.last_sequence, e.sequence);
            ++stats_.events_applied;
            return;
        default: break;
    }

    if (!ws.alive) {
        ++stats_.dead_worker_dropped;
        return;
    }
    if (e.generation < ws.generation) {
        ++stats_.stale_dropped;
        return;
    }
    if (e.generation > ws.generation) {
        // We missed a CACHE_RESET: everything we know about this worker is stale.
        purge_worker_locked(e.worker);
        ws.generation = e.generation;
        ++stats_.generation_resyncs;
    }
    ws.last_sequence = std::max(ws.last_sequence, e.sequence);

    Record& r = records_[e.hash];
    if (r.locs.empty()) {
        r.parent = e.parent;
        r.model_digest = e.model_digest;
        r.token_count = e.token_count;
    }
    BlockLocation* l = loc_locked(r, e.worker);
    if (l && e.sequence <= l->sequence) {
        ++stats_.stale_dropped;
        return;
    }
    if (!l) {
        r.locs.push_back(BlockLocation{e.worker, e.tier, false, false, 0});
        l = &r.locs.back();
    }
    l->sequence = e.sequence;
    switch (e.type) {
        case EventType::BlockCreated:
            // Payload not yet durable; availability is signalled by BLOCK_STORED.
            break;
        case EventType::BlockStored:
        case EventType::BlockPromoted:
        case EventType::BlockDemoted:
        case EventType::BlockTransferCompleted:
            l->tier = e.tier;
            l->available = true;
            l->transferring = false;
            break;
        case EventType::BlockTransferStarted:
            l->available = true;  // source copy stays readable
            l->transferring = true;
            break;
        case EventType::BlockTransferFailed:
            l->tier = e.tier;
            l->transferring = false;
            break;
        case EventType::BlockRemoved:
            l->available = false;  // tombstone keeps the sequence to reject late events
            l->transferring = false;
            break;
        default: break;
    }
    ++stats_.events_applied;
}

PrefixQueryResult PrefixCacheIndex::query(std::span<const BlockHash> chain, const BlockHash& model_digest,
                                          uint32_t block_tokens) const {
    std::lock_guard lk(mu_);
    ++stats_.queries;
    PrefixQueryResult res;
    std::unordered_map<WorkerId, WorkerPrefixMatch> active;
    std::vector<WorkerPrefixMatch> finished;
    for (std::size_t i = 0; i < chain.size(); ++i) {
        auto it = records_.find(chain[i]);
        std::unordered_set<WorkerId> present;
        if (it != records_.end()) {
            if (it->second.model_digest != model_digest) {
                ++res.incompatible_blocks;
            } else {
                for (const auto& l : it->second.locs) {
                    if (!l.available) continue;
                    auto ws = workers_.find(l.worker);
                    if (ws == workers_.end() || !ws->second.alive) continue;
                    if (i == 0) {
                        WorkerPrefixMatch m;
                        m.worker = l.worker;
                        active.emplace(l.worker, m);
                    }
                    if (auto a = active.find(l.worker); a != active.end()) {
                        a->second.blocks += 1;
                        a->second.tokens += it->second.token_count ? it->second.token_count : block_tokens;
                        a->second.tiers.push_back(l.tier);
                        a->second.any_transferring = a->second.any_transferring || l.transferring;
                        present.insert(l.worker);
                    }
                }
            }
        }
        // A worker whose chain breaks here can never match later blocks
        // (a later block without its causal prefix is not reusable).
        for (auto a = active.begin(); a != active.end();) {
            if (!present.count(a->first)) {
                finished.push_back(std::move(a->second));
                a = active.erase(a);
            } else {
                ++a;
            }
        }
        if (active.empty()) break;
    }
    for (auto& [_, m] : active) finished.push_back(std::move(m));
    std::sort(finished.begin(), finished.end(), [](const auto& a, const auto& b) {
        return a.blocks != b.blocks ? a.blocks > b.blocks : a.worker < b.worker;
    });
    res.workers = std::move(finished);
    if (!res.workers.empty()) {
        res.longest_blocks = res.workers.front().blocks;
        res.longest_tokens = res.workers.front().tokens;
    }
    return res;
}

std::vector<BlockLocation> PrefixCacheIndex::locations(const BlockHash& h) const {
    std::lock_guard lk(mu_);
    std::vector<BlockLocation> out;
    auto it = records_.find(h);
    if (it == records_.end()) return out;
    for (const auto& l : it->second.locs)
        if (l.available) out.push_back(l);
    return out;
}

bool PrefixCacheIndex::contains(const BlockHash& h) const {
    return !locations(h).empty();
}

ReconcileReport PrefixCacheIndex::diff_locked(const CacheSnapshot& snap) const {
    ReconcileReport rep;
    std::unordered_map<BlockHash, const SnapshotEntry*, BlockHashHasher> truth;
    for (const auto& b : snap.blocks)
        if (b.available) truth[b.hash] = &b;
    std::size_t seen = 0;
    for (const auto& [h, r] : records_) {
        for (const auto& l : r.locs) {
            if (l.worker != snap.worker || !l.available) continue;
            auto t = truth.find(h);
            if (t == truth.end()) {
                ++rep.removed;  // index claims a block the worker does not have
            } else {
                ++seen;
                if (t->second->tier != l.tier) ++rep.changed;
            }
        }
    }
    rep.added = truth.size() - seen;  // blocks the index is missing
    return rep;
}

ReconcileReport PrefixCacheIndex::diff(const CacheSnapshot& snap) const {
    std::lock_guard lk(mu_);
    return diff_locked(snap);
}

ReconcileReport PrefixCacheIndex::reconcile(const CacheSnapshot& snap) {
    std::lock_guard lk(mu_);
    ReconcileReport rep = diff_locked(snap);
    purge_worker_locked(snap.worker);
    WorkerState& ws = workers_[snap.worker];
    ws.alive = true;
    ws.generation = snap.generation;
    ws.last_sequence = snap.sequence;
    for (const auto& b : snap.blocks) {
        if (!b.available) continue;
        Record& r = records_[b.hash];
        if (r.locs.empty()) {
            r.parent = b.parent;
            r.model_digest = b.model_digest;
            r.token_count = b.token_count;
        }
        r.locs.push_back(BlockLocation{snap.worker, b.tier, true, false, snap.sequence});
    }
    ++stats_.reconciliations;
    stats_.reconcile_added += rep.added;
    stats_.reconcile_removed += rep.removed;
    stats_.reconcile_changed += rep.changed;
    return rep;
}

void PrefixCacheIndex::clear() {
    std::lock_guard lk(mu_);
    records_.clear();
    workers_.clear();
}

IndexStats PrefixCacheIndex::stats() const {
    std::lock_guard lk(mu_);
    return stats_;
}

std::size_t PrefixCacheIndex::size() const {
    std::lock_guard lk(mu_);
    std::size_t n = 0;
    for (const auto& [_, r] : records_)
        for (const auto& l : r.locs)
            if (l.available) {
                ++n;
                break;
            }
    return n;
}

bool PrefixCacheIndex::worker_alive(WorkerId w) const {
    std::lock_guard lk(mu_);
    auto it = workers_.find(w);
    return it != workers_.end() && it->second.alive;
}

}  // namespace stateflow
