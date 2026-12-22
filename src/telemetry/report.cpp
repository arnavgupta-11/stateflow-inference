// SPDX-License-Identifier: Apache-2.0
#include "stateflow/report.hpp"

#include <cstdio>
#include <initializer_list>
#include <sstream>
#include <string>

namespace stateflow {

namespace {

std::string fmt(double v, int prec = 2) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f", prec, v);
    return buf;
}

std::string pct(double v) {
    return fmt(v * 100.0, 1) + "%";
}

std::string human_bytes(double b) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    int u = 0;
    while (b >= 1024.0 && u < 4) {
        b /= 1024.0;
        ++u;
    }
    return fmt(b, u ? 1 : 0) + " " + units[u];
}

double at(const json::Value& v, std::initializer_list<const char*> path, double def = 0.0) {
    const json::Value* cur = &v;
    for (const char* k : path) {
        cur = cur->find(k);
        if (!cur) return def;
    }
    return cur->is_number() ? cur->as_double() : def;
}

std::string str_at(const json::Value& v, std::initializer_list<const char*> path) {
    const json::Value* cur = &v;
    for (const char* k : path) {
        cur = cur->find(k);
        if (!cur) return "";
    }
    if (cur->is_string()) return cur->as_string();
    if (cur->is_bool()) return cur->as_bool() ? "yes" : "no";
    if (cur->is_number()) return fmt(cur->as_double(), 0);
    return "";
}

std::string run_label(const json::Value& r) {
    std::string p = r.get_string("preset");
    if (!p.empty()) return p;
    return str_at(r, {"policy", "scheduler"}) + "/" + str_at(r, {"policy", "eviction"});
}

}  // namespace

std::string render_report_markdown(const json::Value& r) {
    std::ostringstream o;
    o << "# StateFlow simulation report: " << r.get_string("name") << "\n\n";
    o << "- Version: " << r.get_string("stateflow_version") << "\n";
    o << "- Scheduler: `" << str_at(r, {"policy", "scheduler"}) << "`, eviction: `" << str_at(r, {"policy", "eviction"})
      << "`, peer pull: " << str_at(r, {"policy", "peer_pull"}) << ", cache: " << str_at(r, {"policy", "cache_enabled"})
      << "\n";
    o << "- Workload: `" << str_at(r, {"workload", "pattern"}) << "`, " << str_at(r, {"workload", "requests"})
      << " requests, seed " << str_at(r, {"seed"}) << "\n";
    o << "- Workers: " << str_at(r, {"policy", "workers"}) << ", block size: " << str_at(r, {"policy", "block_tokens"})
      << " tokens (" << human_bytes(at(r, {"policy", "block_bytes"})) << " logical KV per block)\n\n";

    o << "> **Modeled** numbers come from configured cost models in simulated time. **Measured** numbers are real\n"
         "> wall-clock observations on the machine that ran the simulation. They are never mixed.\n\n";

    o << "## Latency (modeled)\n\n| Metric | Mean | P50 | P95 | P99 |\n|---|---:|---:|---:|---:|\n";
    for (const char* m : {"ttft_ms", "e2e_ms", "queue_ms", "retrieval_ms"}) {
        o << "| " << m << " | " << fmt(at(r, {"modeled", m, "mean"})) << " | " << fmt(at(r, {"modeled", m, "p50"}))
          << " | " << fmt(at(r, {"modeled", m, "p95"})) << " | " << fmt(at(r, {"modeled", m, "p99"})) << " |\n";
    }
    if (const auto* bp = r.find("modeled") ? r.find("modeled")->find("ttft_ms_by_priority") : nullptr;
        bp && bp->is_object() && !bp->as_object().empty()) {
        o << "\n**TTFT by priority (ms):**\n\n| Priority | Count | P50 | P95 | P99 |\n|---|---:|---:|---:|---:|\n";
        for (const auto& [k, v] : bp->as_object())
            o << "| " << k << " | " << fmt(v.get_double("count"), 0) << " | " << fmt(v.get_double("p50")) << " | "
              << fmt(v.get_double("p95")) << " | " << fmt(v.get_double("p99")) << " |\n";
    }
    o << "\n- Throughput: " << fmt(at(r, {"modeled", "throughput_rps"})) << " req/s over "
      << fmt(at(r, {"modeled", "makespan_s"})) << " s; completed " << str_at(r, {"modeled", "completed"})
      << ", rejected " << str_at(r, {"modeled", "rejected"}) << "\n";
    o << "- Deadline attainment (interactive TTFT targets): " << pct(at(r, {"modeled", "deadline_attainment"})) << "\n";
    o << "- Prefill compute: " << fmt(at(r, {"modeled", "prefill_compute_s"}))
      << " s; avoided by reuse: " << fmt(at(r, {"modeled", "prefill_compute_avoided_s"}))
      << " s; spent on retrieval: " << fmt(at(r, {"modeled", "retrieval_time_s"})) << " s\n\n";

    o << "## Cache\n\n| Metric | Value |\n|---|---:|\n";
    o << "| Request prefix hit rate | " << pct(at(r, {"cache", "request_prefix_hit_rate"})) << " |\n";
    o << "| Token hit rate | " << pct(at(r, {"cache", "token_hit_rate"})) << " |\n";
    o << "| Block hit rate | " << pct(at(r, {"cache", "block_hit_rate"})) << " |\n";
    o << "| Reused tokens (local / peer) | " << str_at(r, {"cache", "reused_tokens_local"}) << " / "
      << str_at(r, {"cache", "reused_tokens_peer"}) << " |\n";
    for (const char* k : {"inserts", "promotions", "demotions", "evictions", "expirations", "transfer_failures",
                          "checksum_failures", "stale_index_requests", "fallback_requests", "insert_skipped"})
        o << "| " << k << " | " << str_at(r, {"cache", k}) << " |\n";
    o << "\n| Tier | Capacity (all workers) | Used at end | Utilization | Blocks |\n|---|---:|---:|---:|---:|\n";
    if (const auto* c = r.find("cache"); c && c->find("tiers"))
        for (const auto& t : c->find("tiers")->as_array())
            o << "| " << t.get_string("tier") << " | " << human_bytes(t.get_double("capacity_bytes")) << " | "
              << human_bytes(t.get_double("used_bytes")) << " | " << pct(t.get_double("utilization")) << " | "
              << fmt(t.get_double("blocks"), 0) << " |\n";

    o << "\n## Scheduling (modeled)\n\n| Worker | Role | Served | Utilization |\n|---|---|---:|---:|\n";
    if (const auto* m = r.find("modeled"); m && m->find("scheduling"))
        for (const auto& w : m->find("scheduling")->find("workers")->as_array())
            o << "| " << w.get_string("worker") << " | " << w.get_string("role") << " | "
              << fmt(w.get_double("served"), 0) << " | " << pct(w.get_double("utilization")) << " |\n";
    o << "\n- Load CV: " << fmt(at(r, {"modeled", "scheduling", "load_cv"}), 3)
      << ", Jain index: " << fmt(at(r, {"modeled", "scheduling", "load_jain_index"}), 3) << "\n";
    o << "- Transfer bytes per request: " << human_bytes(at(r, {"modeled", "transfer", "transfer_bytes_per_request"}))
      << " (restore " << human_bytes(at(r, {"modeled", "transfer", "restore_bytes"})) << ", peer "
      << human_bytes(at(r, {"modeled", "transfer", "p2p_bytes"})) << ", KV hand-off "
      << human_bytes(at(r, {"modeled", "transfer", "kv_handoff_bytes"})) << ")\n\n";

    o << "## Index and faults\n\n";
    o << "- Events published/applied/dropped: " << str_at(r, {"index", "events_published"}) << " / "
      << str_at(r, {"index", "events_applied"}) << " / " << str_at(r, {"index", "events_dropped"}) << "\n";
    o << "- Reconciliations: " << str_at(r, {"index", "reconciliations"}) << " (repaired "
      << str_at(r, {"index", "reconcile_added"}) << " missing, " << str_at(r, {"index", "reconcile_removed"})
      << " phantom, " << str_at(r, {"index", "reconcile_changed"}) << " moved)\n";
    o << "- Final index divergence from authoritative cache state: " << str_at(r, {"index", "final_divergence"})
      << "\n";
    o << "- Worker failures: " << str_at(r, {"faults", "worker_failures"})
      << ", re-dispatched requests: " << str_at(r, {"faults", "redispatched_requests"})
      << ", P2P failures: " << str_at(r, {"faults", "p2p_failures"}) << "\n\n";

    o << "## Measured on this machine\n\n";
    o << "- Wall time: " << fmt(at(r, {"measured", "wall_time_s"}), 3)
      << " s; peak RSS: " << fmt(at(r, {"measured", "peak_rss_mb"}), 1) << " MiB\n";
    o << "- Scheduler decision: mean " << fmt(at(r, {"measured", "scheduler_decision_us", "mean"}), 2) << " us, p99 "
      << fmt(at(r, {"measured", "scheduler_decision_us", "p99"}), 2) << " us\n";
    o << "- Prefix index query: mean " << fmt(at(r, {"measured", "index_query_us", "mean"}), 2) << " us, p99 "
      << fmt(at(r, {"measured", "index_query_us", "p99"}), 2) << " us\n";
    o << "- Real tier I/O time (host RAM + filesystem + in-memory simulated tiers): "
      << fmt(at(r, {"measured", "tier_io_wall_ms"}), 1) << " ms\n";
    return o.str();
}

std::string render_comparison_markdown(const json::Value& cmp) {
    std::ostringstream o;
    o << "# StateFlow policy comparison: " << cmp.get_string("name") << "\n\n";
    o << "> All latency and throughput figures are **modeled** (simulated time, configured costs). "
         "Decision overhead is **measured** wall-clock.\n\n";
    o << "| Policy | TTFT p50 (ms) | TTFT p95 (ms) | TTFT p99 (ms) | E2E p95 (ms) | Token hit | Req hit | Peer tokens "
         "| "
         "Evictions | Load CV | Util max | Rejected | Decision us (measured) |\n";
    o << "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|\n";
    if (const auto* runs = cmp.find("runs")) {
        for (const auto& r : runs->as_array()) {
            o << "| " << run_label(r) << " | " << fmt(at(r, {"modeled", "ttft_ms", "p50"})) << " | "
              << fmt(at(r, {"modeled", "ttft_ms", "p95"})) << " | " << fmt(at(r, {"modeled", "ttft_ms", "p99"}))
              << " | " << fmt(at(r, {"modeled", "e2e_ms", "p95"})) << " | " << pct(at(r, {"cache", "token_hit_rate"}))
              << " | " << pct(at(r, {"cache", "request_prefix_hit_rate"})) << " | "
              << str_at(r, {"cache", "reused_tokens_peer"}) << " | " << str_at(r, {"cache", "evictions"}) << " | "
              << fmt(at(r, {"modeled", "scheduling", "load_cv"}), 3) << " | "
              << pct(at(r, {"modeled", "scheduling", "utilization_max"})) << " | " << str_at(r, {"modeled", "rejected"})
              << " | " << fmt(at(r, {"measured", "scheduler_decision_us", "mean"}), 2) << " |\n";
        }
    }
    return o.str();
}

std::string render_tier_benchmark_markdown(const json::Value& b) {
    std::ostringstream o;
    o << "# StateFlow tier benchmark (measured)\n\n";
    o << "Real operations on this machine: host-memory buffers and filesystem files. Simulated tiers are excluded "
         "because their costs are configured, not measured.\n\n";
    o << "| Tier | Payload | Ops | Put p50 (us) | Put p99 (us) | Get p50 (us) | Get p99 (us) | Write MB/s | Read MB/s "
         "|\n";
    o << "|---|---:|---:|---:|---:|---:|---:|---:|---:|\n";
    if (const auto* rs = b.find("results"))
        for (const auto& r : rs->as_array())
            o << "| " << r.get_string("tier") << " | " << human_bytes(r.get_double("payload_bytes")) << " | "
              << fmt(r.get_double("ops"), 0) << " | " << fmt(at(r, {"put_us", "p50"})) << " | "
              << fmt(at(r, {"put_us", "p99"})) << " | " << fmt(at(r, {"get_us", "p50"})) << " | "
              << fmt(at(r, {"get_us", "p99"})) << " | " << fmt(r.get_double("write_mb_s"), 1) << " | "
              << fmt(r.get_double("read_mb_s"), 1) << " |\n";
    if (const auto* a = b.find("async_demotion")) {
        o << "\nAsync transfer engine (" << fmt(a->get_double("threads"), 0) << " threads): demoted "
          << fmt(a->get_double("blocks"), 0) << " blocks of " << human_bytes(a->get_double("payload_bytes"))
          << " host -> disk in " << fmt(a->get_double("wall_ms"), 1) << " ms (" << fmt(a->get_double("blocks_per_s"), 0)
          << " blocks/s), coalesced duplicates: " << fmt(a->get_double("coalesced"), 0) << ".\n";
    }
    return o.str();
}

std::string render_markdown(const json::Value& doc) {
    if (doc.find("runs")) return render_comparison_markdown(doc);
    if (doc.find("results") && doc.find("benchmark")) return render_tier_benchmark_markdown(doc);
    return render_report_markdown(doc);
}

}  // namespace stateflow
