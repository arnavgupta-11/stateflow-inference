// SPDX-License-Identifier: Apache-2.0
// Deterministic workload generator. Uses StateFlow's own RNG so a seed yields
// the same trace on every platform and standard library.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "stateflow/hash.hpp"
#include "stateflow/trace.hpp"

namespace stateflow {

const char* to_string(WorkloadPattern p) {
    switch (p) {
        case WorkloadPattern::SharedPrefix: return "shared_prefix";
        case WorkloadPattern::MultiTurn: return "multi_turn";
        case WorkloadPattern::Agent: return "agent";
        case WorkloadPattern::LongContext: return "long_context";
        case WorkloadPattern::Burst: return "burst";
        case WorkloadPattern::Thrashing: return "thrashing";
        case WorkloadPattern::WorkerFailure: return "worker_failure";
        case WorkloadPattern::MixedPriority: return "mixed_priority";
    }
    return "unknown";
}

std::optional<WorkloadPattern> pattern_from_string(std::string_view s) {
    for (int i = 0; i <= static_cast<int>(WorkloadPattern::MixedPriority); ++i) {
        auto p = static_cast<WorkloadPattern>(i);
        if (s == to_string(p)) return p;
    }
    if (s == "agent_workflow") return WorkloadPattern::Agent;
    if (s == "burst_traffic" || s == "bursty") return WorkloadPattern::Burst;
    if (s == "cache_thrashing") return WorkloadPattern::Thrashing;
    return std::nullopt;
}

WorkloadSpec WorkloadSpec::from_json(const json::Value& v, uint64_t default_seed) {
    WorkloadSpec s;
    if (auto p = pattern_from_string(v.get_string("pattern", "shared_prefix")))
        s.pattern = *p;
    else
        throw std::runtime_error("workload.pattern: unknown pattern '" + v.get_string("pattern") + "'");
    s.seed = static_cast<uint64_t>(v.get_int("seed", static_cast<int64_t>(default_seed)));
    s.request_count = static_cast<uint32_t>(v.get_int("request_count", s.request_count));
    s.arrival = v.get_string("arrival_distribution", s.arrival);
    s.rate_rps = v.get_double("rate_rps", s.rate_rps);
    s.burst_rate_rps = v.get_double("burst_rate_rps", s.burst_rate_rps);
    s.burst_on_s = v.get_double("burst_on_s", s.burst_on_s);
    s.burst_off_s = v.get_double("burst_off_s", s.burst_off_s);
    s.tenants = static_cast<uint32_t>(std::max<int64_t>(1, v.get_int("tenants", s.tenants)));
    s.cross_tenant_sharing = v.get_bool("cross_tenant_sharing", s.cross_tenant_sharing);
    s.num_prefixes = static_cast<uint32_t>(std::max<int64_t>(1, v.get_int("num_prefixes", s.num_prefixes)));
    s.prefix_tokens = static_cast<uint32_t>(v.get_int("prefix_tokens", s.prefix_tokens));
    s.zipf_s = v.get_double("zipf_s", s.zipf_s);
    s.suffix_tokens_min = static_cast<uint32_t>(v.get_int("suffix_tokens_min", s.suffix_tokens_min));
    s.suffix_tokens_max = static_cast<uint32_t>(v.get_int("suffix_tokens_max", s.suffix_tokens_max));
    s.output_tokens_min = static_cast<uint32_t>(v.get_int("output_tokens_min", s.output_tokens_min));
    s.output_tokens_max = static_cast<uint32_t>(v.get_int("output_tokens_max", s.output_tokens_max));
    s.turns = static_cast<uint32_t>(std::max<int64_t>(1, v.get_int("turns", s.turns)));
    s.think_time_s = v.get_double("think_time_s", s.think_time_s);
    s.documents = static_cast<uint32_t>(std::max<int64_t>(1, v.get_int("documents", s.documents)));
    s.document_tokens = static_cast<uint32_t>(v.get_int("document_tokens", s.document_tokens));
    s.long_tokens_min = static_cast<uint32_t>(v.get_int("long_tokens_min", s.long_tokens_min));
    s.long_tokens_max = static_cast<uint32_t>(v.get_int("long_tokens_max", s.long_tokens_max));
    s.interactive_fraction = v.get_double("interactive_fraction", s.interactive_fraction);
    s.interactive_deadline_us = v.get_int("interactive_deadline_us", s.interactive_deadline_us);
    if (s.pattern == WorkloadPattern::Burst && !v.find("arrival_distribution")) s.arrival = "bursty";
    return s;
}

json::Value WorkloadSpec::to_json() const {
    json::Value v;
    v.set("pattern", to_string(pattern));
    v.set("seed", seed);
    v.set("request_count", request_count);
    v.set("arrival_distribution", arrival);
    v.set("rate_rps", rate_rps);
    v.set("burst_rate_rps", burst_rate_rps);
    v.set("burst_on_s", burst_on_s);
    v.set("burst_off_s", burst_off_s);
    v.set("tenants", tenants);
    v.set("cross_tenant_sharing", cross_tenant_sharing);
    v.set("num_prefixes", num_prefixes);
    v.set("prefix_tokens", prefix_tokens);
    v.set("zipf_s", zipf_s);
    v.set("suffix_tokens_min", suffix_tokens_min);
    v.set("suffix_tokens_max", suffix_tokens_max);
    v.set("output_tokens_min", output_tokens_min);
    v.set("output_tokens_max", output_tokens_max);
    v.set("turns", turns);
    v.set("think_time_s", think_time_s);
    v.set("documents", documents);
    v.set("document_tokens", document_tokens);
    v.set("long_tokens_min", long_tokens_min);
    v.set("long_tokens_max", long_tokens_max);
    v.set("interactive_fraction", interactive_fraction);
    v.set("interactive_deadline_us", interactive_deadline_us);
    return v;
}

namespace {

/// Arrival process producing monotonically increasing timestamps.
class Arrivals {
public:
    Arrivals(const WorkloadSpec& s, Rng rng) : s_(s), rng_(rng) {}
    SimTimeUs next() {
        if (s_.arrival == "uniform") {
            t_ += 1e6 / std::max(1e-9, s_.rate_rps);
        } else if (s_.arrival == "bursty" || s_.pattern == WorkloadPattern::Burst) {
            // On/off modulated Poisson process.
            const double period = (s_.burst_on_s + s_.burst_off_s) * 1e6;
            while (true) {
                double phase = std::fmod(t_, period);
                bool on = phase < s_.burst_on_s * 1e6;
                double rate = on ? s_.burst_rate_rps : s_.rate_rps;
                double gap = rng_.exponential(1e6 / std::max(1e-9, rate));
                double boundary = on ? (t_ - phase + s_.burst_on_s * 1e6) : (t_ - phase + period);
                if (t_ + gap <= boundary) {
                    t_ += gap;
                    break;
                }
                t_ = boundary;  // memoryless: restart in the next phase
            }
        } else {
            t_ += rng_.exponential(1e6 / std::max(1e-9, s_.rate_rps));
        }
        return static_cast<SimTimeUs>(t_);
    }

private:
    const WorkloadSpec& s_;
    Rng rng_;
    double t_ = 0;
};

uint32_t uniform_u32(Rng& rng, uint32_t lo, uint32_t hi) {
    return static_cast<uint32_t>(rng.uniform_int(lo, std::max(lo, hi)));
}

uint64_t content_seed(uint64_t base, uint64_t kind, uint64_t id) {
    return mix64(base ^ mix64(kind * 1000003 + id));
}

struct Builder {
    const WorkloadSpec& s;
    std::vector<Request> out;

    Request make(SimTimeUs arrival, uint32_t tenant_idx, Priority prio) {
        Request r;
        r.arrival_us = arrival;
        r.tenant = "tenant-" + std::to_string(tenant_idx);
        if (s.cross_tenant_sharing) r.share_scope = "public";
        r.priority = prio;
        if (prio == Priority::Interactive) r.deadline_us = s.interactive_deadline_us;
        return r;
    }
    void respond(Request& r, Rng& rng, uint32_t lo, uint32_t hi) {
        r.output_tokens = uniform_u32(rng, lo, hi);
        r.response.push_back(Segment{rng.next_u64(), r.output_tokens, {}});
    }
};

// System prompts are identical across tenants (same seed): whether they can be
// shared is decided purely by the cache namespace (research question 13).
void gen_shared_prefix(Builder& b, Rng& rng) {
    const auto& s = b.s;
    Arrivals arr(s, rng.fork(1));
    ZipfSampler pick(s.num_prefixes, s.zipf_s);
    for (uint32_t i = 0; i < s.request_count; ++i) {
        uint32_t tenant = static_cast<uint32_t>(rng.uniform_int(0, s.tenants - 1));
        Request r = b.make(arr.next(), tenant, Priority::Interactive);
        auto p = pick.sample(rng);
        r.prompt.push_back(Segment{content_seed(s.seed, 1, p), s.prefix_tokens, {}});
        r.prompt.push_back(Segment{rng.next_u64(), uniform_u32(rng, s.suffix_tokens_min, s.suffix_tokens_max), {}});
        b.respond(r, rng, s.output_tokens_min, s.output_tokens_max);
        r.session = i;
        b.out.push_back(std::move(r));
    }
}

void gen_multi_turn(Builder& b, Rng& rng) {
    const auto& s = b.s;
    Arrivals arr(s, rng.fork(2));
    ZipfSampler pick(s.num_prefixes, s.zipf_s);
    const uint32_t sessions = std::max<uint32_t>(1, (s.request_count + s.turns - 1) / s.turns);
    for (uint32_t sess = 0; sess < sessions; ++sess) {
        SimTimeUs t = arr.next();
        uint32_t tenant = static_cast<uint32_t>(rng.uniform_int(0, s.tenants - 1));
        std::vector<Segment> history;
        history.push_back(Segment{content_seed(s.seed, 1, pick.sample(rng)), s.prefix_tokens, {}});
        for (uint32_t turn = 0; turn < s.turns && b.out.size() < s.request_count; ++turn) {
            Request r = b.make(t, tenant, Priority::Interactive);
            r.session = sess;
            r.prompt = history;
            r.prompt.push_back(Segment{rng.next_u64(), uniform_u32(rng, s.suffix_tokens_min, s.suffix_tokens_max), {}});
            b.respond(r, rng, s.output_tokens_min, s.output_tokens_max);
            history = r.prompt;
            history.push_back(r.response.front());
            b.out.push_back(std::move(r));
            t += static_cast<SimTimeUs>(rng.exponential(s.think_time_s * 1e6)) + 1;
        }
    }
}

void gen_agent(Builder& b, Rng& rng) {
    const auto& s = b.s;
    Arrivals arr(s, rng.fork(3));
    ZipfSampler pick_instr(s.num_prefixes, s.zipf_s);
    ZipfSampler pick_doc(s.documents, s.zipf_s);
    uint32_t wf = 0;
    while (b.out.size() < s.request_count) {
        SimTimeUs t = arr.next();
        uint32_t tenant = static_cast<uint32_t>(rng.uniform_int(0, s.tenants - 1));
        bool batch = rng.uniform() > s.interactive_fraction;
        std::vector<Segment> ctx;
        ctx.push_back(Segment{content_seed(s.seed, 1, pick_instr.sample(rng)), s.prefix_tokens, {}});
        ctx.push_back(Segment{content_seed(s.seed, 2, pick_doc.sample(rng)), s.document_tokens, {}});
        const uint32_t steps = uniform_u32(rng, 3, 8);
        for (uint32_t step = 0; step < steps && b.out.size() < s.request_count; ++step) {
            Priority prio = batch ? Priority::Batch : (step == 0 ? Priority::Interactive : Priority::Agent);
            Request r = b.make(t, tenant, prio);
            r.session = wf;
            r.prompt = ctx;
            r.prompt.push_back(Segment{rng.next_u64(), uniform_u32(rng, 32, 256), {}});  // tool output / step input
            b.respond(r, rng, 16, 128);
            ctx = r.prompt;
            ctx.push_back(r.response.front());
            b.out.push_back(std::move(r));
            t += static_cast<SimTimeUs>(rng.uniform_int(200'000, 2'000'000));  // tool latency
        }
        ++wf;
    }
}

void gen_long_context(Builder& b, Rng& rng) {
    const auto& s = b.s;
    Arrivals arr(s, rng.fork(4));
    ZipfSampler pick_doc(s.documents, s.zipf_s);
    std::vector<uint32_t> doc_len(s.documents);
    Rng len_rng(content_seed(s.seed, 9, 0));
    for (auto& l : doc_len) l = uniform_u32(len_rng, s.long_tokens_min, s.long_tokens_max);
    for (uint32_t i = 0; i < s.request_count; ++i) {
        uint32_t tenant = static_cast<uint32_t>(rng.uniform_int(0, s.tenants - 1));
        Request r = b.make(arr.next(), tenant, Priority::Interactive);
        r.deadline_us = 0;
        auto d = pick_doc.sample(rng);
        r.prompt.push_back(Segment{content_seed(s.seed, 2, d), doc_len[d], {}});
        r.prompt.push_back(Segment{rng.next_u64(), uniform_u32(rng, 32, 256), {}});
        b.respond(r, rng, 16, 1024);
        r.session = i;
        b.out.push_back(std::move(r));
    }
}

void gen_mixed_priority(Builder& b, Rng& rng) {
    const auto& s = b.s;
    Arrivals arr(s, rng.fork(5));
    ZipfSampler pick(s.num_prefixes, s.zipf_s);
    for (uint32_t i = 0; i < s.request_count; ++i) {
        uint32_t tenant = static_cast<uint32_t>(rng.uniform_int(0, s.tenants - 1));
        bool interactive = rng.uniform() < s.interactive_fraction;
        Request r = b.make(arr.next(), tenant, interactive ? Priority::Interactive : Priority::Batch);
        r.session = i;
        if (interactive) {
            r.prompt.push_back(Segment{content_seed(s.seed, 1, pick.sample(rng)), s.prefix_tokens, {}});
            r.prompt.push_back(Segment{rng.next_u64(), uniform_u32(rng, s.suffix_tokens_min, s.suffix_tokens_max), {}});
            b.respond(r, rng, s.output_tokens_min, s.output_tokens_max);
        } else {
            r.prompt.push_back(Segment{rng.next_u64(), uniform_u32(rng, 2048, 8192), {}});
            b.respond(r, rng, 256, 1024);
        }
        b.out.push_back(std::move(r));
    }
}

}  // namespace

std::vector<Request> generate_workload(const WorkloadSpec& spec) {
    Builder b{spec, {}};
    b.out.reserve(spec.request_count);
    Rng rng(mix64(spec.seed ^ 0x574F524B4C4F4144ULL));
    switch (spec.pattern) {
        case WorkloadPattern::SharedPrefix:
        case WorkloadPattern::Burst:
        case WorkloadPattern::WorkerFailure: gen_shared_prefix(b, rng); break;
        case WorkloadPattern::Thrashing: {
            WorkloadSpec t = spec;
            if (t.num_prefixes < 256) t.num_prefixes = 512;
            t.zipf_s = 0.0;  // uniform popularity: no hot set
            Builder tb{t, {}};
            gen_shared_prefix(tb, rng);
            b.out = std::move(tb.out);
            break;
        }
        case WorkloadPattern::MultiTurn: gen_multi_turn(b, rng); break;
        case WorkloadPattern::Agent: gen_agent(b, rng); break;
        case WorkloadPattern::LongContext: gen_long_context(b, rng); break;
        case WorkloadPattern::MixedPriority: gen_mixed_priority(b, rng); break;
    }
    std::stable_sort(b.out.begin(), b.out.end(),
                     [](const Request& x, const Request& y) { return x.arrival_us < y.arrival_us; });
    for (std::size_t i = 0; i < b.out.size(); ++i) b.out[i].id = RequestId(i);
    return std::move(b.out);
}

}  // namespace stateflow
