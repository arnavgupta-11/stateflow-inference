// SPDX-License-Identifier: Apache-2.0
#include "stateflow/config.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "stateflow/trace.hpp"

namespace stateflow {

namespace {
std::string join(const std::vector<std::string>& v) {
    std::ostringstream os;
    for (std::size_t i = 0; i < v.size(); ++i) os << (i ? "; " : "") << v[i];
    return os.str();
}

/// Illustrative default costs per tier. These are configuration defaults, not
/// measurements or hardware specifications.
TierCostModel default_cost(TierId t) {
    switch (t) {
        case TierId::HBM: return {1.0, 1.0e12};
        case TierId::Host: return {10.0, 25.0e9};
        case TierId::Disk: return {80.0, 3.0e9};
        case TierId::Remote: return {400.0, 1.25e9};
    }
    return {};
}

std::optional<TierId> tier_for_kind(const std::string& kind, const std::string& id) {
    if (auto t = tier_from_string(id)) return t;
    if (kind == "simulated" || kind == "simulated_hbm") return TierId::HBM;
    if (kind == "memory" || kind == "host") return TierId::Host;
    if (kind == "filesystem" || kind == "disk") return TierId::Disk;
    if (kind == "remote_simulated" || kind == "remote") return TierId::Remote;
    return std::nullopt;
}
}  // namespace

ConfigError::ConfigError(std::vector<std::string> errors)
    : std::runtime_error("invalid configuration: " + join(errors)), errors_(std::move(errors)) {}

TierCostTable SimulationConfig::tier_cost_table() const {
    TierCostTable t;
    for (const auto& tc : tiers) t.tiers[tier_index(tc.id)] = tc.cost;
    return t;
}

SimulationConfig SimulationConfig::from_json(const json::Value& v) {
    std::vector<std::string> errs;
    SimulationConfig c;
    c.raw = v.clone();
    if (!v.is_object()) throw ConfigError({"configuration must be a JSON object"});
    c.name = v.get_string("name", c.name);
    c.seed = static_cast<uint64_t>(v.get_int("seed", static_cast<int64_t>(c.seed)));

    try {
        if (const auto* m = v.find("model")) {
            c.model = ModelFingerprint::from_json(*m);
            c.block_tokens = static_cast<uint32_t>(m->get_int("block_tokens", c.block_tokens));
        }
    } catch (const std::exception& e) {
        errs.emplace_back(e.what());
    }
    for (auto& e : c.model.validate()) errs.push_back(e);
    if (c.block_tokens == 0 || c.block_tokens > 4096) errs.emplace_back("model.block_tokens must be in [1, 4096]");

    if (const auto* m = v.find("cost_model")) c.compute = ComputeCostModel::from_json(*m);
    if (c.compute.prefill_us_per_token < 0 || c.compute.decode_us_per_token < 0)
        errs.emplace_back("cost_model: per-token costs must be >= 0");
    if (const auto* n = v.find("network")) c.network = NetworkModel::from_json(*n);
    if (c.network.bandwidth_bytes_per_s <= 0) errs.emplace_back("network.bandwidth_bytes_per_second must be > 0");

    // Workers.
    std::set<std::string> names;
    if (const auto* ws = v.find("workers"); ws && ws->is_array()) {
        for (const auto& w : ws->as_array()) {
            WorkerSpec s;
            s.name = w.get_string("id", "worker-" + std::to_string(c.workers.size() + 1));
            auto role = role_from_string(w.get_string("role", "unified"));
            if (!role)
                errs.push_back("worker " + s.name + ": unknown role '" + w.get_string("role") + "'");
            else
                s.role = *role;
            s.queue_capacity = static_cast<std::size_t>(w.get_int("queue_capacity", 64));
            if (s.queue_capacity == 0) errs.push_back("worker " + s.name + ": queue_capacity must be > 0");
            if (!names.insert(s.name).second) errs.push_back("duplicate worker id: " + s.name);
            c.workers.push_back(std::move(s));
        }
    } else if (const auto* n = v.find("worker_count")) {
        for (int64_t i = 0; i < n->as_int(); ++i)
            c.workers.push_back({"worker-" + std::to_string(i + 1), WorkerRole::Unified, 64});
    }
    if (c.workers.empty()) errs.emplace_back("at least one worker is required");
    bool has_prefill = false, has_decode = false, has_unified = false;
    for (const auto& w : c.workers) {
        has_prefill |= w.role == WorkerRole::Prefill;
        has_decode |= w.role == WorkerRole::Decode;
        has_unified |= w.role == WorkerRole::Unified;
    }
    if (has_prefill != has_decode) errs.emplace_back("disaggregation requires both prefill and decode workers");
    if (!has_unified && !has_prefill && !c.workers.empty()) errs.emplace_back("no worker can serve prefill");

    // Tiers.
    std::set<TierId> seen;
    if (const auto* ts = v.find("memory_tiers"); ts && ts->is_array()) {
        for (const auto& t : ts->as_array()) {
            TierConfig tc;
            tc.kind = t.get_string("type", "");
            auto id = tier_for_kind(tc.kind, t.get_string("id", ""));
            if (!id) {
                errs.push_back("memory tier '" + t.get_string("id") + "': unknown type '" + tc.kind + "'");
                continue;
            }
            tc.id = *id;
            if (tc.kind.empty())
                tc.kind = tc.id == TierId::HBM    ? "simulated"
                          : tc.id == TierId::Host ? "memory"
                          : tc.id == TierId::Disk ? "filesystem"
                                                  : "remote_simulated";
            tc.capacity_bytes = static_cast<uint64_t>(t.get_int("capacity_bytes", 0));
            if (tc.capacity_bytes == 0)
                errs.push_back(std::string("memory tier ") + to_string(tc.id) + ": capacity_bytes must be > 0");
            tc.cost = default_cost(tc.id);
            tc.cost.latency_us = t.get_double("latency_us", tc.cost.latency_us);
            tc.cost.bandwidth_bytes_per_s = t.get_double("bandwidth_bytes_per_second", tc.cost.bandwidth_bytes_per_s);
            if (tc.cost.bandwidth_bytes_per_s <= 0)
                errs.push_back(std::string("memory tier ") + to_string(tc.id) + ": bandwidth must be > 0");
            tc.path = t.get_string("path", "");
            tc.fsync = t.get_bool("fsync", false);
            if (!seen.insert(tc.id).second) errs.push_back(std::string("duplicate memory tier: ") + to_string(tc.id));
            c.tiers.push_back(std::move(tc));
        }
    }
    if (c.tiers.empty()) errs.emplace_back("at least one memory tier is required");
    std::sort(c.tiers.begin(), c.tiers.end(), [](const auto& a, const auto& b) { return a.id < b.id; });

    if (const auto* s = v.find("scheduler")) {
        try {
            c.scheduler = SchedulerConfig::from_json(*s);
        } catch (const std::exception& e) {
            errs.emplace_back(e.what());
        }
    }
    if (c.scheduler.transfer_cost_bias <= 0) errs.emplace_back("scheduler.transfer_cost_bias must be > 0");

    if (const auto* e = v.find("eviction")) {
        auto k = eviction_policy_from_string(e->get_string("policy", "lru"));
        if (!k)
            errs.push_back("eviction.policy: unknown policy '" + e->get_string("policy") + "'");
        else
            c.eviction = *k;
        c.eviction_params.ttl_us = e->get_int("ttl_us", 0);
        c.eviction_params.half_life_us = e->get_double("half_life_us", c.eviction_params.half_life_us);
        if (c.eviction == EvictionPolicyKind::TTL && c.eviction_params.ttl_us <= 0)
            errs.emplace_back("eviction.ttl_us must be > 0 for the ttl policy");
    }

    if (const auto* cc = v.find("cache")) {
        c.cache_enabled = cc->get_bool("enabled", c.cache_enabled);
        c.cache_responses = cc->get_bool("cache_responses", c.cache_responses);
        c.verify_checksums = cc->get_bool("verify_checksums", c.verify_checksums);
        c.allow_offload = cc->get_bool("allow_offload", c.allow_offload);
        c.materialize_bytes =
            static_cast<uint64_t>(cc->get_int("materialize_bytes", static_cast<int64_t>(c.materialize_bytes)));
        c.data_dir = cc->get_string("data_dir", c.data_dir);
        c.keep_data = cc->get_bool("keep_data", c.keep_data);
    }
    if (c.materialize_bytes == 0) errs.emplace_back("cache.materialize_bytes must be > 0");

    if (const auto* f = v.find("faults")) {
        c.faults.transfer_failure_probability = f->get_double("transfer_failure_probability", 0);
        c.faults.checksum_corruption_probability = f->get_double("checksum_corruption_probability", 0);
        c.faults.p2p_failure_probability = f->get_double("p2p_failure_probability", 0);
        c.faults.event_drop_probability = f->get_double("event_drop_probability", 0);
        c.faults.reconcile_interval_us = f->get_int("reconcile_interval_us", 0);
        for (double p : {c.faults.transfer_failure_probability, c.faults.checksum_corruption_probability,
                         c.faults.p2p_failure_probability, c.faults.event_drop_probability})
            if (p < 0 || p > 1) errs.emplace_back("faults: probabilities must be within [0, 1]");
        if (const auto* wf = f->find("worker_failures")) {
            for (const auto& x : wf->as_array()) {
                WorkerFailureSpec s{x.get_string("worker"), x.get_int("at_us"), x.get_int("recover_at_us")};
                if (!names.count(s.worker)) errs.push_back("faults.worker_failures: unknown worker '" + s.worker + "'");
                if (s.recover_at_us && s.recover_at_us <= s.at_us)
                    errs.push_back("faults.worker_failures: recover_at_us must be after at_us");
                c.faults.worker_failures.push_back(s);
            }
        }
    }

    if (const auto* w = v.find("workload")) {
        c.workload = w->clone();
        if (!w->find("trace")) {
            try {
                (void)WorkloadSpec::from_json(*w, c.seed);
            } catch (const std::exception& e) {
                errs.emplace_back(e.what());
            }
        }
    }
    if (const auto* o = v.find("output")) c.journal_path = o->get_string("journal_path", "");

    if (!errs.empty()) throw ConfigError(std::move(errs));
    return c;
}

std::vector<std::string> validate_config(const json::Value& v) {
    try {
        (void)SimulationConfig::from_json(v);
    } catch (const ConfigError& e) {
        return e.errors();
    } catch (const std::exception& e) {
        return {e.what()};
    }
    return {};
}

std::vector<std::string> known_presets() {
    return {"no_cache",   "round_robin",   "least_queued",
            "local_only", "prefix",        "prefix_affinity",
            "affinity",   "adaptive",      "adaptive_no_p2p",
            "p2p",        "never_restore", "always_restore",
            "hbm_only",   "tiered",        "lru",
            "fifo",       "lfu",           "ttl",
            "cost_aware", "prefix_aware"};
}

json::Value apply_preset(const json::Value& config, const std::string& preset) {
    json::Value c = config.clone();
    std::size_t start = 0;
    while (start <= preset.size()) {
        std::size_t plus = preset.find('+', start);
        std::string p = preset.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        start = plus == std::string::npos ? preset.size() + 1 : plus + 1;
        if (p.empty() || p == "tiered" || p == "baseline") continue;
        if (p == "no_cache") {
            json::set_path(c, "cache.enabled", "false");
            json::set_path(c, "scheduler.policy", "\"least_queued\"");
        } else if (p == "round_robin" || p == "least_queued" || p == "prefix" || p == "affinity" || p == "adaptive") {
            json::set_path(c, "scheduler.policy", "\"" + p + "\"");
        } else if (p == "local_only") {
            json::set_path(c, "scheduler.policy", "\"least_queued\"");
        } else if (p == "prefix_affinity") {
            json::set_path(c, "scheduler.policy", "\"prefix\"");
        } else if (p == "adaptive_no_p2p") {
            json::set_path(c, "scheduler.policy", "\"adaptive\"");
            json::set_path(c, "scheduler.allow_peer_pull", "false");
        } else if (p == "never_restore") {
            // Cache normally but recompute anything not already in the fastest tier.
            json::set_path(c, "scheduler.policy", "\"adaptive\"");
            json::set_path(c, "scheduler.allow_peer_pull", "false");
            json::set_path(c, "scheduler.transfer_cost_bias", "1e9");
        } else if (p == "always_restore") {
            // Reuse every cached block wherever it lives, ignoring transfer cost.
            json::set_path(c, "scheduler.policy", "\"adaptive\"");
            json::set_path(c, "scheduler.allow_peer_pull", "false");
            json::set_path(c, "scheduler.consider_transfer_cost", "false");
        } else if (p == "p2p") {
            json::set_path(c, "scheduler.policy", "\"adaptive\"");
            json::set_path(c, "scheduler.allow_peer_pull", "true");
            json::set_path(c, "network.p2p_enabled", "true");
        } else if (p == "hbm_only") {
            if (auto* tiers = c.find_mut("memory_tiers"); tiers && tiers->is_array() && !tiers->as_array().empty()) {
                json::Array keep;
                for (const auto& t : tiers->as_array()) {
                    auto id = tier_for_kind(t.get_string("type"), t.get_string("id"));
                    if (id == TierId::HBM) keep.push_back(t);
                }
                *tiers = json::Value(std::move(keep));
            }
        } else if (eviction_policy_from_string(p)) {
            json::set_path(c, "eviction.policy", "\"" + p + "\"");
            if (p == "ttl" && !(c.find("eviction") && c.find("eviction")->find("ttl_us")))
                json::set_path(c, "eviction.ttl_us", "60000000");
        } else {
            throw std::runtime_error("unknown preset '" + p + "'");
        }
    }
    c.set("preset", preset);
    return c;
}

}  // namespace stateflow
