// SPDX-License-Identifier: Apache-2.0
#include "stateflow/simulator.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include <bits/types/struct_rusage.h>

#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>

#include <sys/resource.h>
#endif

#include "stateflow/hash.hpp"
#include "stateflow/trace.hpp"

namespace stateflow {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

std::vector<Request> load_requests(const SimulationConfig& cfg, const std::string& base_dir) {
    if (cfg.workload.is_null()) throw std::runtime_error("configuration has no workload section");
    if (const auto* t = cfg.workload.find("trace")) {
        fs::path p = t->as_string();
        if (p.is_relative() && !base_dir.empty() && !fs::exists(p)) p = fs::path(base_dir) / p;
        return read_trace(p.string());
    }
    return generate_workload(WorkloadSpec::from_json(cfg.workload, cfg.seed));
}

namespace {

enum class EvType : uint8_t {
    Arrival,
    PrefillDone,
    Complete,
    DecodeReady,
    WorkerFail,
    WorkerRecover,
    Reconcile,
    Maintenance,
    PrefetchDone
};

struct Ev {
    SimTimeUs t = 0;
    uint64_t seq = 0;
    EvType type = EvType::Arrival;
    std::size_t worker = 0;
    uint64_t epoch = 0;
    std::size_t req = 0;
    bool operator>(const Ev& o) const { return t != o.t ? t > o.t : seq > o.seq; }
};

struct Pending {
    std::size_t req = 0;
    Decision decision;
    SimTimeUs enqueued = 0;
    double est_service_us = 0;
};

struct Active {
    std::size_t req = 0;
    std::vector<BlockHash> pinned;
    SimTimeUs busy_until = 0;
    bool decode_phase = false;
};

struct SimWorker {
    WorkerSpec spec;
    WorkerId id{0};
    std::unique_ptr<CacheManager> cache;
    std::vector<Pending> queue;
    bool alive = true;
    uint64_t epoch = 0;
    SimTimeUs link_free_at = 0;
    SimTimeUs busy_since = 0;
    double busy_us = 0;
    uint64_t served = 0;
    std::optional<Active> active;
};

struct ReqState {
    std::vector<BlockHash> chain;
    RequestRecord rec;
    uint32_t attempts = 0;
    bool done = false;
    uint64_t reused_blocks = 0;
    // Peer-to-peer prefetch started at dispatch time.
    bool prefetch_pending = false;
    SimTimeUs prefetch_ready = 0;
    std::size_t prefetch_worker = 0, prefetch_peer = 0, prefetch_from = 0, prefetch_to = 0;
    std::unordered_set<BlockHash, BlockHashHasher> prefetched;
    std::vector<BlockHash> prefetch_pins;
};

class IndexSink final : public EventSink {
public:
    IndexSink(PrefixCacheIndex& idx, EventJournal* journal, double drop_p, uint64_t seed)
        : idx_(idx), journal_(journal), drop_p_(drop_p), rng_(seed) {}
    void publish(const CacheEvent& e) override {
        ++published;
        ++by_type[static_cast<std::size_t>(e.type)];
        if (journal_) journal_->publish(e);
        // Worker-level events travel on a reliable control path; block events may be lost.
        bool control = e.type == EventType::WorkerRegistered || e.type == EventType::WorkerRemoved ||
                       e.type == EventType::CacheReset;
        if (!control && rng_.bernoulli(drop_p_)) {
            ++dropped;
            return;
        }
        idx_.apply(e);
    }
    uint64_t published = 0, dropped = 0;
    std::array<uint64_t, 11> by_type{};

private:
    PrefixCacheIndex& idx_;
    EventJournal* journal_;
    double drop_p_;
    Rng rng_;
};

double ns_to_us(uint64_t ns) {
    return static_cast<double>(ns) / 1000.0;
}

}  // namespace

struct Simulator::Impl {
    SimulationConfig cfg;
    std::vector<Request> requests;
    std::vector<ReqState> reqs;
    std::vector<SimWorker> workers;
    std::map<std::string, std::size_t> worker_by_name;
    PrefixCacheIndex index;
    std::unique_ptr<EventJournal> journal;
    std::unique_ptr<IndexSink> sink;
    std::unique_ptr<Scheduler> scheduler;
    TierCostTable tier_costs;
    BlockHash digest;
    uint64_t block_bytes = 0;
    fs::path data_root;
    bool owns_data_root = false;
    Rng fault_rng{1};

    std::priority_queue<Ev, std::vector<Ev>, std::greater<Ev>> events;
    uint64_t ev_seq = 0;
    SimTimeUs now = 0;
    std::size_t outstanding = 0;

    // Counters.
    uint64_t worker_failures = 0, redispatched = 0, p2p_failures = 0, reconcile_runs = 0;
    uint64_t reconcile_added = 0, reconcile_removed = 0, reconcile_changed = 0;
    uint64_t insert_skipped = 0, insert_demotions = 0, insert_evictions = 0;
    std::vector<double> decision_us, index_query_us;

    Impl(SimulationConfig c, std::vector<Request> r) : cfg(std::move(c)), requests(std::move(r)) {
        digest = cfg.model.digest();
        block_bytes = cfg.block_bytes();
        tier_costs = cfg.tier_cost_table();
        scheduler = make_scheduler(cfg.scheduler);
        fault_rng = Rng(mix64(cfg.seed ^ 0xFA0175));
        if (!cfg.journal_path.empty()) journal = EventJournal::open(cfg.journal_path);
        sink = std::make_unique<IndexSink>(index, journal.get(), cfg.faults.event_drop_probability,
                                           mix64(cfg.seed ^ 0xD20F));

        if (cfg.data_dir.empty()) {
            static std::atomic<uint64_t> counter{0};
            uint64_t tag = mix64(static_cast<uint64_t>(Clock::now().time_since_epoch().count()) ^ counter++);
#if defined(__unix__) || defined(__APPLE__)
            tag ^= static_cast<uint64_t>(::getpid());
#endif
            data_root = fs::temp_directory_path() / ("stateflow-" + BlockHash{tag, 1}.hex().substr(0, 12));
            owns_data_root = !cfg.keep_data;
        } else {
            data_root = cfg.data_dir;
        }

        for (std::size_t i = 0; i < cfg.workers.size(); ++i) {
            SimWorker w;
            w.spec = cfg.workers[i];
            w.id = WorkerId(static_cast<uint32_t>(i));
            std::vector<std::unique_ptr<StorageTier>> tiers;
            for (const auto& tc : cfg.tiers) {
                TierConfig t = tc;
                if (t.kind == "filesystem" || t.kind == "disk")
                    t.path = (t.path.empty() ? data_root : fs::path(t.path)) / w.spec.name / "disk";
                auto tier = make_tier(t);
                double put_fail = cfg.faults.transfer_failure_probability;
                double corrupt = cfg.faults.checksum_corruption_probability;
                if (t.id == TierId::HBM) corrupt = 0;  // corruption is modeled on offload tiers
                tier->faults().set_probabilities(put_fail, 0, corrupt, mix64(cfg.seed ^ (i * 131 + tier_index(t.id))));
                tiers.push_back(std::move(tier));
            }
            CacheManagerConfig cc;
            cc.worker = w.id;
            cc.eviction = cfg.eviction;
            cc.eviction_params = cfg.eviction_params;
            cc.verify_checksums = cfg.verify_checksums;
            cc.allow_offload = cfg.allow_offload;
            cc.recompute_us_per_token = cfg.compute.prefill_us_per_token;
            cc.recompute_attn_us_per_token2 = cfg.compute.prefill_attn_us_per_token2;
            w.cache = std::make_unique<CacheManager>(cc, std::move(tiers), sink.get());
            worker_by_name[w.spec.name] = i;
            workers.push_back(std::move(w));
        }
        reqs.resize(requests.size());
        // Reject impossible requests before simulating: a prompt longer than the
        // model's context window cannot be served, and an absurd one would make
        // the run hash billions of tokens.
        for (const auto& req : requests) {
            const uint64_t total = req.prompt_tokens() + req.response_tokens();
            if (total > cfg.model.max_context || req.output_tokens > cfg.model.max_context)
                throw std::invalid_argument("request " + std::to_string(req.id.value) + " needs " +
                                            std::to_string(std::max<uint64_t>(total, req.output_tokens)) +
                                            " tokens of context, more than model.max_context (" +
                                            std::to_string(cfg.model.max_context) + ")");
        }
    }

    ~Impl() {
        workers.clear();  // close tier files before removing the directory
        if (owns_data_root) {
            std::error_code ec;
            fs::remove_all(data_root, ec);
        }
    }

    void push(SimTimeUs t, EvType type, std::size_t worker = 0, uint64_t epoch = 0, std::size_t req = 0) {
        events.push(Ev{t, ev_seq++, type, worker, epoch, req});
    }

    KVBlockMetadata make_meta(std::size_t req_idx, const std::vector<BlockHash>& chain, std::size_t i) const {
        const Request& r = requests[req_idx];
        KVBlockMetadata m;
        m.hash = chain[i];
        m.parent = i ? chain[i - 1] : BlockHash{};
        m.model_digest = digest;
        m.tenant_id = r.tenant;
        m.session_id = r.session;
        m.depth = static_cast<uint32_t>(i);
        m.token_start = i * cfg.block_tokens;
        m.token_count = cfg.block_tokens;
        m.payload_bytes = block_bytes;
        m.dtype = cfg.model.kv_dtype;
        m.layout = cfg.model.kv_layout;
        return m;
    }

    double est_service_us(const Pending& p) const {
        const Request& r = requests[p.req];
        return p.decision.est_retrieval_us + p.decision.est_prefill_us +
               cfg.compute.decode_us(r.output_tokens, r.prompt_tokens());
    }

    double est_queue_delay(const SimWorker& w) const {
        double d = 0;
        if (w.active) d += static_cast<double>(std::max<SimTimeUs>(0, w.active->busy_until - now));
        for (const auto& p : w.queue) d += p.est_service_us;
        return d;
    }

    std::vector<WorkerView> views() const {
        std::vector<WorkerView> v;
        v.reserve(workers.size());
        for (const auto& w : workers) {
            WorkerView wv;
            wv.id = w.id;
            wv.role = w.spec.role;
            wv.alive = w.alive;
            wv.queue_length = w.queue.size() + (w.active ? 1 : 0);
            wv.queue_capacity = w.spec.queue_capacity;
            wv.est_queue_delay_us = est_queue_delay(w);
            wv.link_delay_us = static_cast<double>(std::max<SimTimeUs>(0, w.link_free_at - now));
            if (auto* t = w.cache->tier(w.cache->fastest_tier())) wv.fast_free_bytes = t->free_bytes();
            v.push_back(wv);
        }
        return v;
    }

    // ---------------------------------------------------------------- arrival

    void on_arrival(std::size_t ri) {
        ReqState& rs = reqs[ri];
        const Request& r = requests[ri];
        ++rs.attempts;
        if (rs.chain.empty() && r.prompt_tokens() >= cfg.block_tokens)
            rs.chain = request_chain(r, digest, cfg.block_tokens, false);

        PrefixQueryResult prefix;
        if (cfg.cache_enabled) {
            auto t0 = Clock::now();
            prefix = index.query(rs.chain, digest, cfg.block_tokens);
            index_query_us.push_back(ns_to_us(static_cast<uint64_t>((Clock::now() - t0).count())));
        }
        auto wv = views();
        SchedulingContext ctx;
        ctx.request = &r;
        ctx.chain = rs.chain;
        ctx.prompt_tokens = r.prompt_tokens();
        ctx.block_tokens = cfg.block_tokens;
        ctx.block_bytes = block_bytes;
        ctx.prefix = cfg.cache_enabled ? &prefix : nullptr;
        ctx.workers = wv;
        ctx.tier_costs = &tier_costs;
        ctx.compute = &cfg.compute;
        ctx.network = &cfg.network;
        ctx.now = now;
        auto t0 = Clock::now();
        Decision d = scheduler->decide(ctx);
        decision_us.push_back(ns_to_us(static_cast<uint64_t>((Clock::now() - t0).count())));

        RequestRecord& rec = rs.rec;
        rec.id = r.id.value;
        rec.priority = r.priority;
        rec.tenant = r.tenant;
        rec.arrival = r.arrival_us;
        rec.deadline_us = r.deadline_us;
        rec.prompt_tokens = r.prompt_tokens();
        rec.output_tokens = r.output_tokens;
        rec.blocks_requested = static_cast<uint32_t>(rs.chain.size());
        rec.attempts = rs.attempts;
        if (!d.admitted) {
            rec.rejected = true;
            rec.completion = rec.first_token = now;
            finish(ri);
            return;
        }
        rec.planned = d.strategy;
        rec.est_total_us = d.est_total_us;
        rec.index_predicted_blocks = static_cast<uint32_t>(d.local_blocks);
        std::size_t wi = d.worker.value;
        if (d.strategy == ReuseStrategy::PeerPull) start_prefetch(ri, wi, d);
        Pending p{ri, d, now, 0};
        p.est_service_us = est_service_us(p);
        workers[wi].queue.push_back(std::move(p));
        try_start(wi);
    }

    /// Begin pulling blocks [local, local + peer_blocks) from the peer. The data
    /// movement is modeled on the network link of both workers and overlaps with
    /// the time the request spends queued.
    void start_prefetch(std::size_t ri, std::size_t wi, const Decision& d) {
        ReqState& rs = reqs[ri];
        if (!cfg.cache_enabled || !cfg.network.p2p_enabled || d.peer.value >= workers.size() || d.peer.value == wi)
            return;
        SimWorker& w = workers[wi];
        SimWorker& peer = workers[d.peer.value];
        if (!peer.alive) return;
        double dur = cfg.network.latency_us;
        for (std::size_t i = d.local_blocks; i < d.local_blocks + d.peer_blocks && i < rs.chain.size(); ++i) {
            auto v = peer.cache->lookup(rs.chain[i]);
            TierId t = v ? v->tier : peer.cache->fastest_tier();
            dur += tier_costs.restore_us(t, block_bytes) +
                   static_cast<double>(block_bytes) * 1e6 / cfg.network.bandwidth_bytes_per_s;
        }
        SimTimeUs start = std::max({now, w.link_free_at, peer.link_free_at});
        rs.prefetch_ready = start + static_cast<SimTimeUs>(std::ceil(dur));
        w.link_free_at = peer.link_free_at = rs.prefetch_ready;
        rs.prefetch_pending = true;
        rs.prefetch_worker = wi;
        rs.prefetch_peer = d.peer.value;
        rs.prefetch_from = d.local_blocks;
        rs.prefetch_to = std::min(rs.chain.size(), d.local_blocks + d.peer_blocks);
        push(rs.prefetch_ready, EvType::PrefetchDone, wi, w.epoch, ri);
    }

    /// Land the prefetched blocks: copy, verify and insert them into the
    /// destination cache, pinned until the request completes.
    void complete_prefetch(std::size_t ri) {
        ReqState& rs = reqs[ri];
        if (!rs.prefetch_pending) return;
        rs.prefetch_pending = false;
        SimWorker& w = workers[rs.prefetch_worker];
        SimWorker& peer = workers[rs.prefetch_peer];
        RequestRecord& rec = rs.rec;
        if (!w.alive) return;
        if (!peer.alive) {
            rec.fallback = true;
            ++p2p_failures;
            return;
        }
        const std::size_t avail = peer.cache->peek_longest_prefix(rs.chain, digest);
        if (avail < rs.prefetch_to) rec.stale_index = true;
        for (std::size_t i = rs.prefetch_from; i < std::min(avail, rs.prefetch_to); ++i) {
            const BlockHash& h = rs.chain[i];
            if (!w.cache->contains_available(h)) {
                if (fault_rng.bernoulli(cfg.faults.p2p_failure_probability)) {
                    ++p2p_failures;
                    rec.fallback = true;
                    break;
                }
                auto data = peer.cache->read_payload(h);
                if (!data) {
                    rec.fallback = true;
                    break;
                }
                OpReport ins = w.cache->insert(make_meta(ri, rs.chain, i), *data, now, w.cache->fastest_tier());
                if (ins.status != CacheStatus::Ok && ins.status != CacheStatus::AlreadyPresent) {
                    rec.fallback = true;
                    break;
                }
                rs.prefetched.insert(h);
                rec.p2p_bytes += block_bytes;
            }
            if (w.cache->pin(h)) rs.prefetch_pins.push_back(h);
        }
    }

    void finish(std::size_t ri) {
        if (reqs[ri].done) return;
        reqs[ri].done = true;
        reqs[ri].chain.clear();
        reqs[ri].chain.shrink_to_fit();
        --outstanding;
    }

    // ---------------------------------------------------------------- execution

    void try_start(std::size_t wi) {
        SimWorker& w = workers[wi];
        if (!w.alive || w.active || w.queue.empty()) return;
        // Priority with aging: a request gains one class per `priority_aging_us` waited.
        std::size_t best = 0;
        double best_key = std::numeric_limits<double>::infinity();
        for (std::size_t i = 0; i < w.queue.size(); ++i) {
            const auto& p = w.queue[i];
            double key = static_cast<double>(requests[p.req].priority) -
                         static_cast<double>(now - p.enqueued) / cfg.scheduler.priority_aging_us;
            if (key < best_key) {
                best_key = key;
                best = i;
            }
        }
        Pending p = std::move(w.queue[best]);
        w.queue.erase(w.queue.begin() + static_cast<std::ptrdiff_t>(best));
        if (w.spec.role == WorkerRole::Decode)
            start_decode(wi, p.req);
        else
            start_prefill(wi, p);
    }

    void start_prefill(std::size_t wi, const Pending& p) {
        SimWorker& w = workers[wi];
        ReqState& rs = reqs[p.req];
        RequestRecord& rec = rs.rec;
        const Request& r = requests[p.req];
        const Decision& d = p.decision;
        const auto& chain = rs.chain;
        rec.start = now;
        rec.worker = w.id;
        w.busy_since = now;

        double t_us = cfg.compute.scheduling_overhead_us;
        if (rs.prefetch_pending) {
            double wait = static_cast<double>(std::max<SimTimeUs>(0, rs.prefetch_ready - now));
            complete_prefetch(p.req);
            rec.p2p_us = wait;
            t_us += wait;
        }
        std::size_t local = cfg.cache_enabled ? w.cache->longest_prefix(chain, digest) : 0;
        rec.stale_index = rec.stale_index || (cfg.cache_enabled && d.local_blocks > local);
        std::size_t k = local;
        if (cfg.scheduler.policy == SchedulerPolicyKind::Adaptive && cfg.scheduler.consider_transfer_cost && local) {
            std::vector<TierId> tiers;
            for (std::size_t i = 0; i < local; ++i) tiers.push_back(w.cache->lookup(chain[i])->tier);
            k = plan_reuse(tiers, r.prompt_tokens(), cfg.block_tokens, block_bytes, tier_costs, cfg.compute,
                           cfg.scheduler.transfer_cost_bias, w.cache->tier(w.cache->fastest_tier())->free_bytes())
                    .blocks;
        }

        Active act;
        act.req = p.req;
        // Pin, then restore lower-tier blocks into the fastest tier.
        for (std::size_t i = 0; i < k; ++i) {
            if (!w.cache->pin(chain[i])) {
                k = i;
                rec.fallback = true;
                break;
            }
            act.pinned.push_back(chain[i]);
        }
        double restore_us = 0;
        const TierId fastest = w.cache->fastest_tier();
        for (std::size_t i = 0; i < k; ++i) {
            auto v = w.cache->lookup(chain[i]);
            if (!v) {
                k = i;
                rec.fallback = true;
                break;
            }
            if (v->tier != fastest) {
                OpReport rep = w.cache->promote(chain[i], now, fastest);
                restore_us += rep.modeled_us;
                if (rep.status != CacheStatus::Ok) {
                    rec.fallback = true;
                    k = i;
                    break;
                }
                rec.restore_bytes += rep.logical_bytes_moved;
                ++rec.blocks_promoted;
            }
            w.cache->touch(chain[i], now);
        }
        // Unpin anything beyond the usable prefix.
        while (act.pinned.size() > k) {
            w.cache->unpin(act.pinned.back());
            act.pinned.pop_back();
        }
        t_us += restore_us;
        rec.restore_us = restore_us;

        // Count reused blocks that arrived by peer-to-peer prefetch.
        std::size_t pulled = 0;
        for (std::size_t i = 0; i < k; ++i)
            if (rs.prefetched.count(chain[i])) ++pulled;
        for (const auto& h : rs.prefetch_pins) act.pinned.push_back(h);  // released at completion
        rs.prefetch_pins.clear();
        rec.local_reused_tokens =
            std::min<uint64_t>(r.prompt_tokens(), (k - pulled) * static_cast<uint64_t>(cfg.block_tokens));
        rec.peer_reused_tokens = std::min<uint64_t>(r.prompt_tokens() - rec.local_reused_tokens,
                                                    pulled * static_cast<uint64_t>(cfg.block_tokens));
        rs.reused_blocks = k;
        rec.blocks_reused = static_cast<uint32_t>(k);
        rec.executed = pulled ? ReuseStrategy::PeerPull : (k ? ReuseStrategy::LocalReuse : ReuseStrategy::Recompute);

        const uint64_t reused = rec.reused_tokens();
        rec.recomputed_tokens = r.prompt_tokens() - reused;
        rec.prefill_us = cfg.compute.prefill_us(rec.recomputed_tokens, reused);
        t_us += static_cast<double>(k) * cfg.compute.cache_integration_us_per_block + rec.prefill_us;

        SimTimeUs done = now + static_cast<SimTimeUs>(std::ceil(t_us));
        act.busy_until = done;
        w.active = std::move(act);
        push(done, EvType::PrefillDone, wi, w.epoch, p.req);
    }

    /// Insert newly computed blocks; returns the modeled time spent making room
    /// for them (demoting or evicting resident blocks).
    double insert_new_blocks(std::size_t wi, std::size_t ri, const std::vector<BlockHash>& chain, std::size_t from,
                             std::vector<BlockHash>* pin_into) {
        if (!cfg.cache_enabled) return 0.0;
        SimWorker& w = workers[wi];
        double displacement = 0;
        for (std::size_t i = from; i < chain.size(); ++i) {
            auto payload = make_synthetic_payload(chain[i], cfg.materialize_bytes);
            OpReport rep = w.cache->insert(make_meta(ri, chain, i), payload, now, w.cache->fastest_tier());
            insert_demotions += rep.demotions;
            insert_evictions += rep.evictions;
            displacement += rep.modeled_us;
            if (rep.status == CacheStatus::Ok || rep.status == CacheStatus::AlreadyPresent) {
                if (rep.status == CacheStatus::Ok) ++reqs[ri].rec.blocks_inserted;
                if (pin_into && w.cache->pin(chain[i])) pin_into->push_back(chain[i]);
            } else {
                ++insert_skipped;
                // A later block is useless without this one (causal prefix): stop.
                break;
            }
        }
        return displacement;
    }

    void on_prefill_done(std::size_t wi, uint64_t epoch, std::size_t ri) {
        SimWorker& w = workers[wi];
        if (!w.alive || epoch != w.epoch || !w.active || w.active->req != ri) return;
        ReqState& rs = reqs[ri];
        const Request& r = requests[ri];
        RequestRecord& rec = rs.rec;
        // New KV needs room in the fastest tier, exactly like restored KV does:
        // the displacement is on the critical path before the first token.
        rec.displacement_us = insert_new_blocks(wi, ri, rs.chain, rs.reused_blocks, &w.active->pinned);
        const SimTimeUs ready = now + static_cast<SimTimeUs>(std::ceil(rec.displacement_us));
        rec.prefill_done = ready;

        // Disaggregated serving: hand the KV state to a decode worker.
        if (w.spec.role == WorkerRole::Prefill) {
            std::optional<std::size_t> best;
            double best_delay = 0;
            for (std::size_t i = 0; i < workers.size(); ++i) {
                if (!workers[i].alive || workers[i].spec.role != WorkerRole::Decode) continue;
                double dl = est_queue_delay(workers[i]);
                if (!best || dl < best_delay) {
                    best = i;
                    best_delay = dl;
                }
            }
            if (best) {
                SimWorker& dw = workers[*best];
                uint64_t bytes = r.prompt_tokens() * cfg.model.kv_bytes_per_token();
                SimTimeUs start = std::max({ready, w.link_free_at, dw.link_free_at});
                double dur = cfg.network.transfer_us(bytes);
                SimTimeUs arrive = start + static_cast<SimTimeUs>(std::ceil(dur));
                w.link_free_at = dw.link_free_at = arrive;
                rec.handoff_bytes = bytes;
                rec.handoff_us = static_cast<double>(arrive - ready);
                rec.decode_worker = dw.id;
                release_worker(wi);
                push(arrive, EvType::DecodeReady, *best, dw.epoch, ri);
                try_start(wi);
                return;
            }
            // No decode worker available: decode locally (degraded mode).
        }
        rec.decode_us = cfg.compute.decode_us(r.output_tokens, r.prompt_tokens());
        rec.first_token = ready + static_cast<SimTimeUs>(std::ceil(cfg.compute.decode_us(1, r.prompt_tokens())));
        SimTimeUs done = ready + static_cast<SimTimeUs>(std::ceil(rec.decode_us));
        w.active->busy_until = done;
        push(done, EvType::Complete, wi, w.epoch, ri);
    }

    void on_decode_ready(std::size_t wi, uint64_t epoch, std::size_t ri) {
        SimWorker& w = workers[wi];
        if (!w.alive || epoch != w.epoch) {
            redispatch(ri);
            return;
        }
        Pending p;
        p.req = ri;
        p.enqueued = now;
        p.est_service_us = cfg.compute.decode_us(requests[ri].output_tokens, requests[ri].prompt_tokens());
        w.queue.push_back(p);
        try_start(wi);
    }

    void start_decode(std::size_t wi, std::size_t ri) {
        SimWorker& w = workers[wi];
        const Request& r = requests[ri];
        RequestRecord& rec = reqs[ri].rec;
        w.busy_since = now;
        rec.decode_us = cfg.compute.decode_us(r.output_tokens, r.prompt_tokens());
        rec.first_token = now + static_cast<SimTimeUs>(std::ceil(cfg.compute.decode_us(1, r.prompt_tokens())));
        SimTimeUs done = now + static_cast<SimTimeUs>(std::ceil(rec.decode_us));
        Active act;
        act.req = ri;
        act.busy_until = done;
        act.decode_phase = true;
        w.active = std::move(act);
        push(done, EvType::Complete, wi, w.epoch, ri);
    }

    void release_worker(std::size_t wi) {
        SimWorker& w = workers[wi];
        if (!w.active) return;
        for (const auto& h : w.active->pinned) w.cache->unpin(h);
        w.busy_us += static_cast<double>(now - w.busy_since);
        ++w.served;
        w.active.reset();
    }

    void on_complete(std::size_t wi, uint64_t epoch, std::size_t ri) {
        SimWorker& w = workers[wi];
        if (!w.alive || epoch != w.epoch || !w.active || w.active->req != ri) return;
        ReqState& rs = reqs[ri];
        rs.rec.completion = now;
        if (!w.active->decode_phase && cfg.cache_enabled && cfg.cache_responses && !requests[ri].response.empty()) {
            auto full = request_chain(requests[ri], digest, cfg.block_tokens, true);
            (void)insert_new_blocks(wi, ri, full, rs.chain.size(), nullptr);  // generated during decode
        }
        release_worker(wi);
        finish(ri);
        try_start(wi);
    }

    // ---------------------------------------------------------------- failures

    void redispatch(std::size_t ri) {
        ReqState& rs = reqs[ri];
        if (rs.done) return;
        ++redispatched;
        RequestRecord fresh;
        rs.rec = fresh;
        rs.reused_blocks = 0;
        if (rs.prefetch_worker < workers.size() && workers[rs.prefetch_worker].alive)
            for (const auto& h : rs.prefetch_pins) workers[rs.prefetch_worker].cache->unpin(h);
        rs.prefetch_pins.clear();
        rs.prefetched.clear();
        rs.prefetch_pending = false;
        push(now, EvType::Arrival, 0, 0, ri);
    }

    void on_worker_fail(std::size_t wi) {
        SimWorker& w = workers[wi];
        if (!w.alive) return;
        ++worker_failures;
        w.alive = false;
        ++w.epoch;
        std::vector<std::size_t> lost;
        if (w.active) {
            lost.push_back(w.active->req);
            w.busy_us += static_cast<double>(now - w.busy_since);
            w.active.reset();  // pins vanish with the cache reset below
        }
        for (const auto& p : w.queue) lost.push_back(p.req);
        w.queue.clear();
        w.cache->reset(now);
        CacheEvent e;
        e.type = EventType::WorkerRemoved;
        e.worker = w.id;
        e.timestamp = now;
        e.generation = w.cache->snapshot().generation;
        sink->publish(e);
        for (auto ri : lost) redispatch(ri);
    }

    void on_worker_recover(std::size_t wi) {
        SimWorker& w = workers[wi];
        if (w.alive) return;
        w.alive = true;
        CacheEvent e;
        e.type = EventType::WorkerRegistered;
        e.worker = w.id;
        e.timestamp = now;
        e.generation = w.cache->snapshot().generation;
        sink->publish(e);
        try_start(wi);
    }

    void on_reconcile() {
        ++reconcile_runs;
        for (auto& w : workers) {
            if (!w.alive) continue;
            auto rep = index.reconcile(w.cache->snapshot());
            reconcile_added += rep.added;
            reconcile_removed += rep.removed;
            reconcile_changed += rep.changed;
        }
        if (outstanding > 0) push(now + cfg.faults.reconcile_interval_us, EvType::Reconcile);
    }

    void on_maintenance() {
        for (auto& w : workers)
            if (w.alive) w.cache->expire(now, cfg.eviction_params.ttl_us);
        if (outstanding > 0)
            push(now + std::max<SimTimeUs>(cfg.eviction_params.ttl_us / 4, 100'000), EvType::Maintenance);
    }

    // ---------------------------------------------------------------- main loop

    json::Value run() {
        auto wall0 = Clock::now();
        outstanding = requests.size();
        for (std::size_t i = 0; i < requests.size(); ++i) push(requests[i].arrival_us, EvType::Arrival, 0, 0, i);
        for (const auto& f : cfg.faults.worker_failures) {
            auto wi = worker_by_name.at(f.worker);
            push(f.at_us, EvType::WorkerFail, wi);
            if (f.recover_at_us) push(f.recover_at_us, EvType::WorkerRecover, wi);
        }
        if (cfg.faults.reconcile_interval_us > 0) push(cfg.faults.reconcile_interval_us, EvType::Reconcile);
        if (cfg.eviction == EvictionPolicyKind::TTL && cfg.eviction_params.ttl_us > 0)
            push(std::max<SimTimeUs>(cfg.eviction_params.ttl_us / 4, 100'000), EvType::Maintenance);

        while (!events.empty()) {
            Ev e = events.top();
            events.pop();
            now = std::max(now, e.t);
            switch (e.type) {
                case EvType::Arrival:
                    if (!reqs[e.req].done) on_arrival(e.req);
                    break;
                case EvType::PrefillDone: on_prefill_done(e.worker, e.epoch, e.req); break;
                case EvType::Complete: on_complete(e.worker, e.epoch, e.req); break;
                case EvType::DecodeReady: on_decode_ready(e.worker, e.epoch, e.req); break;
                case EvType::WorkerFail: on_worker_fail(e.worker); break;
                case EvType::WorkerRecover: on_worker_recover(e.worker); break;
                case EvType::Reconcile: on_reconcile(); break;
                case EvType::Maintenance: on_maintenance(); break;
                case EvType::PrefetchDone:
                    if (reqs[e.req].prefetch_pending && reqs[e.req].prefetch_worker == e.worker &&
                        workers[e.worker].epoch == e.epoch)
                        complete_prefetch(e.req);
                    break;
            }
            // Requests stranded on a dead cluster: nothing can ever serve them.
            if (events.empty() && outstanding > 0) {
                for (std::size_t i = 0; i < reqs.size(); ++i) {
                    if (reqs[i].done) continue;
                    reqs[i].rec.rejected = true;
                    reqs[i].rec.completion = reqs[i].rec.first_token = now;
                    finish(i);
                }
            }
        }
        if (journal) journal->flush();
        double wall_s = std::chrono::duration<double>(Clock::now() - wall0).count();
        return build_results(wall_s);
    }

    json::Value build_results(double wall_s);
};

// -------------------------------------------------------------------- results

json::Value Simulator::Impl::build_results(double wall_s) {
    json::Value out;
    out.set("stateflow_version", STATEFLOW_VERSION);
    out.set("name", cfg.name);
    out.set("preset", cfg.raw.get_string("preset", ""));
    out.set("seed", cfg.seed);

    json::Value pol;
    pol.set("scheduler", to_string(cfg.scheduler.policy));
    pol.set("eviction", to_string(cfg.eviction));
    pol.set("cache_enabled", cfg.cache_enabled);
    pol.set("peer_pull", cfg.scheduler.allow_peer_pull && cfg.network.p2p_enabled);
    pol.set("transfer_cost_bias", cfg.scheduler.transfer_cost_bias);
    json::Value tiers{json::Array{}};
    for (const auto& t : cfg.tiers) tiers.push_back(to_string(t.id));
    pol.set("tiers", std::move(tiers));
    pol.set("workers", cfg.workers.size());
    pol.set("block_tokens", cfg.block_tokens);
    pol.set("block_bytes", block_bytes);
    pol.set("model_digest", digest.hex());
    out.set("policy", std::move(pol));

    json::Value wl = cfg.workload.is_null() ? json::Value(json::Object{}) : cfg.workload.clone();
    wl.set("requests", requests.size());
    out.set("workload", std::move(wl));

    // Per-request aggregation.
    std::vector<double> ttft, e2e, queue, restore, handoff;
    std::array<std::vector<double>, 3> ttft_by_prio;
    uint64_t completed = 0, rejected = 0, prompt_total = 0, reused_local = 0, reused_peer = 0;
    uint64_t requests_with_hit = 0, blocks_req = 0, blocks_reused = 0, stale = 0, fallbacks = 0;
    uint64_t restore_bytes = 0, p2p_bytes = 0, handoff_bytes = 0, deadline_total = 0, deadline_met = 0;
    double avoided_us = 0, retrieval_us = 0, recompute_us = 0;
    std::map<std::string, uint64_t> strat_planned, strat_exec;
    SimTimeUs first_arrival = requests.empty() ? 0 : requests.front().arrival_us, last_done = 0;
    for (const auto& rs : reqs) {
        const auto& r = rs.rec;
        if (r.rejected) {
            ++rejected;
            continue;
        }
        ++completed;
        ttft.push_back(r.ttft_us());
        e2e.push_back(r.e2e_us());
        queue.push_back(r.queue_us());
        restore.push_back(r.restore_us + r.p2p_us);
        if (r.handoff_bytes) handoff.push_back(r.handoff_us);
        ttft_by_prio[static_cast<std::size_t>(r.priority)].push_back(r.ttft_us());
        prompt_total += r.prompt_tokens;
        reused_local += r.local_reused_tokens;
        reused_peer += r.peer_reused_tokens;
        if (r.reused_tokens() > 0) ++requests_with_hit;
        blocks_req += r.blocks_requested;
        blocks_reused += r.blocks_reused;
        stale += r.stale_index;
        fallbacks += r.fallback;
        restore_bytes += r.restore_bytes;
        p2p_bytes += r.p2p_bytes;
        handoff_bytes += r.handoff_bytes;
        retrieval_us += r.restore_us + r.p2p_us;
        double full = cfg.compute.prefill_us(r.prompt_tokens, 0);
        recompute_us += r.prefill_us;
        avoided_us += full - r.prefill_us;
        if (r.deadline_us > 0) {
            ++deadline_total;
            if (r.ttft_us() <= static_cast<double>(r.deadline_us)) ++deadline_met;
        }
        ++strat_planned[to_string(r.planned)];
        ++strat_exec[to_string(r.executed)];
        last_done = std::max(last_done, r.completion);
    }
    const double makespan_s = std::max(1e-9, static_cast<double>(last_done - first_arrival) / 1e6);
    const double ms = 1e-3;

    json::Value mod;
    mod.set("note", "Simulated-time results derived from configured cost models; not hardware measurements.");
    mod.set("completed", completed);
    mod.set("rejected", rejected);
    mod.set("makespan_s", makespan_s);
    mod.set("throughput_rps", static_cast<double>(completed) / makespan_s);
    mod.set("ttft_ms", summarize(ttft).to_json(ms));
    mod.set("e2e_ms", summarize(e2e).to_json(ms));
    mod.set("queue_ms", summarize(queue).to_json(ms));
    mod.set("retrieval_ms", summarize(restore).to_json(ms));
    json::Value byp;
    for (std::size_t p = 0; p < 3; ++p)
        if (!ttft_by_prio[p].empty())
            byp.set(to_string(static_cast<Priority>(p)), summarize(ttft_by_prio[p]).to_json(ms));
    mod.set("ttft_ms_by_priority", byp.is_null() ? json::Value(json::Object{}) : std::move(byp));
    mod.set("deadline_attainment",
            deadline_total ? static_cast<double>(deadline_met) / static_cast<double>(deadline_total) : 1.0);
    mod.set("prefill_tokens_total", prompt_total);
    mod.set("prefill_tokens_avoided", reused_local + reused_peer);
    mod.set("prefill_compute_s", recompute_us / 1e6);
    mod.set("prefill_compute_avoided_s", avoided_us / 1e6);
    mod.set("retrieval_time_s", retrieval_us / 1e6);
    double displacement_total = 0;
    for (const auto& rs : reqs) displacement_total += rs.rec.displacement_us;
    mod.set("new_block_displacement_s", displacement_total / 1e6);

    std::vector<double> util, served;
    json::Value per_worker{json::Array{}};
    for (const auto& w : workers) {
        double u = std::min(1.0, w.busy_us / (makespan_s * 1e6));
        util.push_back(u);
        served.push_back(static_cast<double>(w.served));
        json::Value pw;
        pw.set("worker", w.spec.name);
        pw.set("role", to_string(w.spec.role));
        pw.set("served", w.served);
        pw.set("utilization", u);
        pw.set("alive_at_end", w.alive);
        per_worker.push_back(std::move(pw));
    }
    double util_mean = 0;
    for (double u : util) util_mean += u;
    util_mean /= std::max<std::size_t>(1, util.size());
    json::Value sched;
    sched.set("workers", std::move(per_worker));
    sched.set("utilization_mean", util_mean);
    sched.set("utilization_max", util.empty() ? 0.0 : *std::max_element(util.begin(), util.end()));
    sched.set("load_cv", coefficient_of_variation(served));
    sched.set("load_jain_index", jain_index(served));
    json::Value sp, se;
    for (auto& [k, v] : strat_planned) sp.set(k, v);
    for (auto& [k, v] : strat_exec) se.set(k, v);
    sched.set("strategy_planned", sp.is_null() ? json::Value(json::Object{}) : std::move(sp));
    sched.set("strategy_executed", se.is_null() ? json::Value(json::Object{}) : std::move(se));
    mod.set("scheduling", std::move(sched));

    json::Value xfer;
    xfer.set("restore_bytes", restore_bytes);
    xfer.set("p2p_bytes", p2p_bytes);
    xfer.set("kv_handoff_bytes", handoff_bytes);
    xfer.set("transfer_bytes_per_request",
             completed ? static_cast<double>(restore_bytes + p2p_bytes + handoff_bytes) / static_cast<double>(completed)
                       : 0.0);
    xfer.set("p2p_failures", p2p_failures);
    if (!handoff.empty()) xfer.set("kv_handoff_ms", summarize(handoff).to_json(ms));
    mod.set("transfer", std::move(xfer));
    out.set("modeled", std::move(mod));

    // Cache.
    CacheCounters tot;
    json::Value tiers_out{json::Array{}};
    std::map<TierId, std::array<uint64_t, 3>> tier_tot;  // capacity, used, blocks
    double measured_io_ns = 0;
    json::Value io_out{json::Array{}};
    for (const auto& w : workers) {
        auto c = w.cache->counters();
        tot.inserts += c.inserts;
        tot.insert_failures += c.insert_failures;
        tot.duplicate_inserts += c.duplicate_inserts;
        tot.promotions += c.promotions;
        tot.demotions += c.demotions;
        tot.evictions += c.evictions;
        tot.removals += c.removals;
        tot.expirations += c.expirations;
        tot.transfer_failures += c.transfer_failures;
        tot.checksum_failures += c.checksum_failures;
        tot.bytes_promoted += c.bytes_promoted;
        tot.bytes_demoted += c.bytes_demoted;
        tot.modeled_transfer_us += c.modeled_transfer_us;
        for (const auto& u : w.cache->tier_usage()) {
            auto& tt = tier_tot[u.tier];
            tt[0] += u.capacity_bytes;
            tt[1] += u.used_bytes;
            tt[2] += u.blocks;
            measured_io_ns += static_cast<double>(u.io.measured_put_ns + u.io.measured_get_ns);
            json::Value io;
            io.set("worker", w.spec.name);
            io.set("tier", to_string(u.tier));
            io.set("kind", u.kind);
            io.set("modeled_tier", u.modeled);
            io.set("puts", u.io.puts);
            io.set("gets", u.io.gets);
            io.set("put_failures", u.io.put_failures);
            io.set("materialized_bytes_written", u.io.materialized_bytes_written);
            io.set("materialized_bytes_read", u.io.materialized_bytes_read);
            io.set("wall_put_ms", static_cast<double>(u.io.measured_put_ns) / 1e6);
            io.set("wall_get_ms", static_cast<double>(u.io.measured_get_ns) / 1e6);
            io_out.push_back(std::move(io));
        }
    }
    uint64_t cached_tokens = 0, cached_bytes = 0;
    for (const auto& [t, v] : tier_tot) {
        json::Value tj;
        tj.set("tier", to_string(t));
        tj.set("capacity_bytes", v[0]);
        tj.set("used_bytes", v[1]);
        tj.set("utilization", v[0] ? static_cast<double>(v[1]) / static_cast<double>(v[0]) : 0.0);
        tj.set("blocks", v[2]);
        tiers_out.push_back(std::move(tj));
        cached_tokens += v[2] * cfg.block_tokens;
        cached_bytes += v[1];
    }
    json::Value cache;
    cache.set("enabled", cfg.cache_enabled);
    cache.set("request_prefix_hit_rate",
              completed ? static_cast<double>(requests_with_hit) / static_cast<double>(completed) : 0.0);
    cache.set("token_hit_rate",
              prompt_total ? static_cast<double>(reused_local + reused_peer) / static_cast<double>(prompt_total) : 0.0);
    cache.set("block_hit_rate",
              blocks_req ? static_cast<double>(blocks_reused) / static_cast<double>(blocks_req) : 0.0);
    cache.set("reused_tokens_local", reused_local);
    cache.set("reused_tokens_peer", reused_peer);
    cache.set("inserts", tot.inserts);
    cache.set("insert_failures", tot.insert_failures);
    cache.set("insert_skipped", insert_skipped);
    cache.set("promotions", tot.promotions);
    cache.set("demotions", tot.demotions);
    cache.set("evictions", tot.evictions);
    cache.set("expirations", tot.expirations);
    cache.set("bytes_promoted", tot.bytes_promoted);
    cache.set("bytes_demoted", tot.bytes_demoted);
    cache.set("transfer_failures", tot.transfer_failures);
    cache.set("checksum_failures", tot.checksum_failures);
    cache.set("stale_index_requests", stale);
    cache.set("fallback_requests", fallbacks);
    cache.set("tiers", std::move(tiers_out));
    cache.set("memory_bytes_per_cached_token",
              cached_tokens ? static_cast<double>(cached_bytes) / static_cast<double>(cached_tokens) : 0.0);
    out.set("cache", std::move(cache));

    auto is = index.stats();
    json::Value idx;
    idx.set("events_published", sink->published);
    idx.set("events_dropped", sink->dropped);
    idx.set("events_applied", is.events_applied);
    idx.set("stale_events_dropped", is.stale_dropped);
    idx.set("dead_worker_events_dropped", is.dead_worker_dropped);
    idx.set("generation_resyncs", is.generation_resyncs);
    idx.set("reconciliations", reconcile_runs);
    idx.set("reconcile_added", reconcile_added);
    idx.set("reconcile_removed", reconcile_removed);
    idx.set("reconcile_changed", reconcile_changed);
    idx.set("indexed_blocks", index.size());
    // Final consistency check against authoritative state.
    uint64_t diverged = 0;
    for (const auto& w : workers) {
        if (!w.alive) continue;
        auto d = index.diff(w.cache->snapshot());
        diverged += d.added + d.removed + d.changed;
    }
    idx.set("final_divergence", diverged);
    out.set("index", std::move(idx));

    json::Value faults;
    faults.set("worker_failures", worker_failures);
    faults.set("redispatched_requests", redispatched);
    faults.set("p2p_failures", p2p_failures);
    out.set("faults", std::move(faults));

    json::Value meas;
    meas.set("note", "Real wall-clock and byte counts observed while running the simulation on this machine.");
    meas.set("wall_time_s", wall_s);
    meas.set("scheduler_decision_us", summarize(decision_us).to_json());
    meas.set("index_query_us", summarize(index_query_us).to_json());
    meas.set("tier_io_wall_ms", measured_io_ns / 1e6);
    meas.set("tier_io", std::move(io_out));
#if defined(__unix__) || defined(__APPLE__)
    struct rusage ru {};
    getrusage(RUSAGE_SELF, &ru);
#if defined(__APPLE__)
    meas.set("peak_rss_mb", static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0));
#else
    meas.set("peak_rss_mb", static_cast<double>(ru.ru_maxrss) / 1024.0);
#endif
#endif
    out.set("measured", std::move(meas));
    return out;
}

// -------------------------------------------------------------------- public API

Simulator::Simulator(SimulationConfig cfg, std::vector<Request> requests)
    : impl_(std::make_unique<Impl>(std::move(cfg), std::move(requests))) {}

Simulator::~Simulator() = default;

SimulationResult Simulator::run() {
    SimulationResult r;
    r.results = impl_->run();
    r.requests.reserve(impl_->reqs.size());
    for (const auto& rs : impl_->reqs) r.requests.push_back(rs.rec);
    json::Value state{json::Array{}};
    for (const auto& w : impl_->workers) {
        json::Value wj;
        wj.set("worker", w.spec.name);
        wj.set("alive", w.alive);
        auto snap = w.cache->snapshot();
        wj.set("generation", snap.generation);
        json::Value tiers{json::Array{}};
        for (const auto& u : w.cache->tier_usage()) {
            json::Value t;
            t.set("tier", to_string(u.tier));
            t.set("kind", u.kind);
            t.set("modeled", u.modeled);
            t.set("capacity_bytes", u.capacity_bytes);
            t.set("used_bytes", u.used_bytes);
            t.set("blocks", u.blocks);
            tiers.push_back(std::move(t));
        }
        wj.set("tiers", std::move(tiers));
        json::Value blocks{json::Array{}};
        for (const auto& b : snap.blocks) {
            auto v = w.cache->lookup(b.hash);
            if (!v) continue;
            json::Value bj;
            bj.set("block_id", b.hash.hex());
            bj.set("parent", v->meta.parent.hex());
            bj.set("tenant", v->meta.tenant_id);
            bj.set("depth", v->meta.depth);
            bj.set("token_start", v->meta.token_start);
            bj.set("token_count", v->meta.token_count);
            bj.set("payload_bytes", v->meta.payload_bytes);
            bj.set("state", v->state_string());
            bj.set("checksum", static_cast<int64_t>(v->meta.checksum));
            bj.set("access_count", v->meta.access_count);
            bj.set("created_at_us", v->meta.created_at);
            bj.set("last_accessed_at_us", v->meta.last_accessed_at);
            blocks.push_back(std::move(bj));
        }
        wj.set("blocks", std::move(blocks));
        state.push_back(std::move(wj));
    }
    r.final_state = std::move(state);
    return r;
}

std::size_t Simulator::worker_count() const {
    return impl_->workers.size();
}
CacheManager& Simulator::cache(std::size_t i) {
    return *impl_->workers.at(i).cache;
}
PrefixCacheIndex& Simulator::index() {
    return impl_->index;
}

void write_requests_csv(const std::string& path, const std::vector<RequestRecord>& records) {
    std::ofstream out(path, std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write " + path);
    out << "id,priority,tenant,worker,decode_worker,arrival_us,start_us,prefill_done_us,first_token_us,completion_us,"
           "ttft_us,e2e_us,queue_us,prompt_tokens,output_tokens,local_reused_tokens,peer_reused_tokens,recomputed_"
           "tokens,"
           "blocks_requested,blocks_reused,blocks_promoted,restore_us,p2p_us,prefill_us,displacement_us,decode_us,"
           "handoff_us,restore_bytes,"
           "p2p_bytes,handoff_bytes,planned,executed,stale_index,fallback,rejected,attempts\n";
    auto wid = [](WorkerId w) { return w == kNoWorker ? -1 : static_cast<int64_t>(w.value); };
    for (const auto& r : records) {
        out << r.id << ',' << to_string(r.priority) << ',' << r.tenant << ',' << wid(r.worker) << ','
            << wid(r.decode_worker) << ',' << r.arrival << ',' << r.start << ',' << r.prefill_done << ','
            << r.first_token << ',' << r.completion << ',' << (r.rejected ? 0 : r.ttft_us()) << ','
            << (r.rejected ? 0 : r.e2e_us()) << ',' << (r.rejected ? 0 : r.queue_us()) << ',' << r.prompt_tokens << ','
            << r.output_tokens << ',' << r.local_reused_tokens << ',' << r.peer_reused_tokens << ','
            << r.recomputed_tokens << ',' << r.blocks_requested << ',' << r.blocks_reused << ',' << r.blocks_promoted
            << ',' << r.restore_us << ',' << r.p2p_us << ',' << r.prefill_us << ',' << r.displacement_us << ','
            << r.decode_us << ',' << r.handoff_us << ',' << r.restore_bytes << ',' << r.p2p_bytes << ','
            << r.handoff_bytes << ',' << to_string(r.planned) << ',' << to_string(r.executed) << ',' << r.stale_index
            << ',' << r.fallback << ',' << r.rejected << ',' << r.attempts << '\n';
    }
}

}  // namespace stateflow
