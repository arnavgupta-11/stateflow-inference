// SPDX-License-Identifier: Apache-2.0
#include "stateflow/policy.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <list>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_map>

namespace stateflow {

const char* to_string(EvictionPolicyKind k) {
    switch (k) {
        case EvictionPolicyKind::LRU: return "lru";
        case EvictionPolicyKind::FIFO: return "fifo";
        case EvictionPolicyKind::LFU: return "lfu";
        case EvictionPolicyKind::TTL: return "ttl";
        case EvictionPolicyKind::CostAware: return "cost_aware";
        case EvictionPolicyKind::PrefixAware: return "prefix_aware";
    }
    return "unknown";
}

std::optional<EvictionPolicyKind> eviction_policy_from_string(std::string_view s) {
    if (s == "lru") return EvictionPolicyKind::LRU;
    if (s == "fifo") return EvictionPolicyKind::FIFO;
    if (s == "lfu") return EvictionPolicyKind::LFU;
    if (s == "ttl") return EvictionPolicyKind::TTL;
    if (s == "cost_aware" || s == "cost") return EvictionPolicyKind::CostAware;
    if (s == "prefix_aware" || s == "prefix_retention") return EvictionPolicyKind::PrefixAware;
    return std::nullopt;
}

double cost_aware_score(const VictimInfo& v, SimTimeUs now, double half_life_us) {
    // Value density: recomputation cost avoided per byte retained, boosted by
    // observed reuse frequency and decayed by idle time.
    double age = static_cast<double>(std::max<SimTimeUs>(0, now - v.last_accessed_at));
    double decay = std::exp2(-age / std::max(1.0, half_life_us));
    double freq = 1.0 + std::log1p(static_cast<double>(v.access_count));
    double bytes = static_cast<double>(std::max<uint64_t>(1, v.payload_bytes));
    return (v.recompute_cost_us * freq * decay) / bytes;
}

double prefix_aware_score(const VictimInfo& v, SimTimeUs now, double half_life_us) {
    // A block with cached descendants protects them all: evicting it makes every
    // descendant unusable (a block is only reusable with its causal prefix).
    // Leaves are therefore always evicted before interior blocks; among leaves
    // (or among interior blocks) the cost-aware score decides.
    double base = cost_aware_score(v, now, half_life_us);
    return v.resident_children > 0 ? 1e12 + base * (1.0 + static_cast<double>(v.resident_children)) : base;
}

namespace {

/// LRU / FIFO / TTL share an ordered list; LRU and TTL move to front on access.
class ListPolicy final : public EvictionPolicy {
public:
    ListPolicy(EvictionPolicyKind k, bool move_on_access) : kind_(k), move_on_access_(move_on_access) {}

    void on_insert(const BlockHash& h, SimTimeUs) override {
        if (auto it = pos_.find(h); it != pos_.end()) {
            order_.erase(it->second);
        }
        order_.push_front(h);
        pos_[h] = order_.begin();
    }
    void on_access(const BlockHash& h, SimTimeUs now) override {
        if (!move_on_access_) return;
        if (pos_.count(h)) on_insert(h, now);
    }
    void on_remove(const BlockHash& h) override {
        if (auto it = pos_.find(h); it != pos_.end()) {
            order_.erase(it->second);
            pos_.erase(it);
        }
    }
    std::optional<BlockHash> choose_victim(const std::function<bool(const BlockHash&)>& eligible,
                                           const std::function<VictimInfo(const BlockHash&)>&, SimTimeUs) override {
        for (auto it = order_.rbegin(); it != order_.rend(); ++it)
            if (eligible(*it)) return *it;
        return std::nullopt;
    }
    [[nodiscard]] std::size_t size() const override { return pos_.size(); }
    [[nodiscard]] EvictionPolicyKind kind() const override { return kind_; }

private:
    EvictionPolicyKind kind_;
    bool move_on_access_;
    std::list<BlockHash> order_;  // front = most recent
    std::unordered_map<BlockHash, std::list<BlockHash>::iterator, BlockHashHasher> pos_;
};

class LfuPolicy final : public EvictionPolicy {
public:
    void on_insert(const BlockHash& h, SimTimeUs now) override {
        on_remove(h);
        Key k{1, now, h};
        set_.insert(k);
        keys_[h] = k;
    }
    void on_access(const BlockHash& h, SimTimeUs now) override {
        auto it = keys_.find(h);
        if (it == keys_.end()) return;
        set_.erase(it->second);
        it->second = Key{std::get<0>(it->second) + 1, now, h};
        set_.insert(it->second);
    }
    void on_remove(const BlockHash& h) override {
        if (auto it = keys_.find(h); it != keys_.end()) {
            set_.erase(it->second);
            keys_.erase(it);
        }
    }
    std::optional<BlockHash> choose_victim(const std::function<bool(const BlockHash&)>& eligible,
                                           const std::function<VictimInfo(const BlockHash&)>&, SimTimeUs) override {
        for (const auto& k : set_)
            if (eligible(std::get<2>(k))) return std::get<2>(k);
        return std::nullopt;
    }
    [[nodiscard]] std::size_t size() const override { return keys_.size(); }
    [[nodiscard]] EvictionPolicyKind kind() const override { return EvictionPolicyKind::LFU; }

private:
    using Key = std::tuple<uint64_t, SimTimeUs, BlockHash>;  // (frequency, last access, hash)
    std::set<Key> set_;
    std::unordered_map<BlockHash, Key, BlockHashHasher> keys_;
};

/// Score-based policies scan tracked blocks and evict the lowest score.
class ScorePolicy final : public EvictionPolicy {
public:
    ScorePolicy(EvictionPolicyKind k, EvictionParams p) : kind_(k), params_(p) {}
    void on_insert(const BlockHash& h, SimTimeUs) override { tracked_[h] = true; }
    void on_access(const BlockHash&, SimTimeUs) override {}
    void on_remove(const BlockHash& h) override { tracked_.erase(h); }
    std::optional<BlockHash> choose_victim(const std::function<bool(const BlockHash&)>& eligible,
                                           const std::function<VictimInfo(const BlockHash&)>& info,
                                           SimTimeUs now) override {
        std::optional<BlockHash> best;
        double best_score = std::numeric_limits<double>::infinity();
        for (const auto& [h, _] : tracked_) {
            if (!eligible(h)) continue;
            VictimInfo v = info(h);
            double s = kind_ == EvictionPolicyKind::PrefixAware ? prefix_aware_score(v, now, params_.half_life_us)
                                                                : cost_aware_score(v, now, params_.half_life_us);
            // Deterministic tie-break on hash so runs are reproducible.
            if (!best || s < best_score || (s == best_score && h < *best)) {
                best = h;
                best_score = s;
            }
        }
        return best;
    }
    [[nodiscard]] std::size_t size() const override { return tracked_.size(); }
    [[nodiscard]] EvictionPolicyKind kind() const override { return kind_; }

private:
    EvictionPolicyKind kind_;
    EvictionParams params_;
    std::unordered_map<BlockHash, bool, BlockHashHasher> tracked_;
};

}  // namespace

std::unique_ptr<EvictionPolicy> make_eviction_policy(EvictionPolicyKind k, const EvictionParams& p) {
    switch (k) {
        case EvictionPolicyKind::LRU: return std::make_unique<ListPolicy>(k, true);
        case EvictionPolicyKind::TTL: return std::make_unique<ListPolicy>(k, true);
        case EvictionPolicyKind::FIFO: return std::make_unique<ListPolicy>(k, false);
        case EvictionPolicyKind::LFU: return std::make_unique<LfuPolicy>();
        case EvictionPolicyKind::CostAware:
        case EvictionPolicyKind::PrefixAware: return std::make_unique<ScorePolicy>(k, p);
    }
    return std::make_unique<ListPolicy>(EvictionPolicyKind::LRU, true);
}

}  // namespace stateflow
