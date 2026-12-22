// SPDX-License-Identifier: Apache-2.0
// stateflow command-line interface.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "stateflow/cache_index.hpp"
#include "stateflow/config.hpp"
#include "stateflow/event.hpp"
#include "stateflow/report.hpp"
#include "stateflow/simulator.hpp"
#include "stateflow/tier_benchmark.hpp"
#include "stateflow/trace.hpp"

using namespace stateflow;
namespace fs = std::filesystem;

namespace {

constexpr const char* kUsage = R"(stateflow - cache-aware model-state management and inference orchestration

Usage:
  stateflow validate <config.json> [--set key=value ...]
  stateflow simulate <config.json> [--set key=value ...] [--trace t.jsonl] [--out results.json]
                     [--report report.md] [--requests-csv requests.csv] [--state state.json] [--quiet]
  stateflow replay <trace.jsonl> [--config config.json] [--set ...] [--out results.json] [--report r.md]
  stateflow compare [--config config.json] [--workload trace.jsonl] --policies p1,p2,...
                    [--set ...] [--out comparison.json] [--report comparison.md]
  stateflow report <results.json> [--format markdown|json] [--out file]
  stateflow generate <config.json> --out trace.jsonl [--set ...]
  stateflow inspect block <block_id> --state state.json
  stateflow inspect model <config.json>
  stateflow cache-stats --state state.json
  stateflow benchmark tiers [--dir path] [--ops N] [--threads N] [--fsync] [--out bench.json] [--report r.md]
  stateflow crossover <config.json> [--set ...]
  stateflow journal <events.db|events.jsonl>
  stateflow presets
  stateflow version

--set applies a dotted-path override, e.g. --set scheduler.policy=prefix --set memory_tiers.0.capacity_bytes=1e9
Policies/presets for compare: )";

struct Args {
    std::vector<std::string> positional;
    std::map<std::string, std::string> opts;
    std::vector<std::string> sets;
    bool has(const std::string& k) const { return opts.count(k) > 0; }
    std::string get(const std::string& k, const std::string& def = "") const {
        auto it = opts.find(k);
        return it == opts.end() ? def : it->second;
    }
};

Args parse_args(int argc, char** argv, int start) {
    static const std::vector<std::string> flags = {"--quiet", "--fsync", "--check"};
    Args a;
    for (int i = start; i < argc; ++i) {
        std::string s = argv[i];
        if (s.rfind("--", 0) == 0) {
            if (std::find(flags.begin(), flags.end(), s) != flags.end()) {
                a.opts[s] = "1";
                continue;
            }
            std::string val;
            auto eq = s.find('=');
            if (eq != std::string::npos && s != "--set") {
                val = s.substr(eq + 1);
                s = s.substr(0, eq);
            } else if (i + 1 < argc) {
                val = argv[++i];
            } else {
                throw std::runtime_error("missing value for " + s);
            }
            if (s == "--set")
                a.sets.push_back(val);
            else
                a.opts[s] = val;
        } else {
            a.positional.push_back(s);
        }
    }
    return a;
}

json::Value default_config() {
    return json::parse(R"({
  "name": "default",
  "seed": 42,
  "model": {"model_id": "synthetic-transformer", "revision": "v1", "tokenizer_id": "synthetic-tokenizer-v1",
            "num_layers": 32, "num_attention_heads": 32, "num_kv_heads": 8, "head_dim": 128,
            "kv_dtype": "fp16", "block_tokens": 64},
  "workers": [{"id": "worker-1"}, {"id": "worker-2"}, {"id": "worker-3"}],
  "memory_tiers": [
    {"id": "hbm", "type": "simulated", "capacity_bytes": 2147483648},
    {"id": "host", "type": "memory", "capacity_bytes": 8589934592},
    {"id": "disk", "type": "filesystem", "capacity_bytes": 34359738368}
  ],
  "scheduler": {"policy": "adaptive"},
  "eviction": {"policy": "lru"},
  "workload": {"pattern": "shared_prefix", "request_count": 2000, "rate_rps": 8}
})");
}

json::Value load_config(const std::string& path, const std::vector<std::string>& sets) {
    json::Value cfg = path.empty() ? default_config() : json::parse_file(path);
    for (const auto& s : sets) {
        auto eq = s.find('=');
        if (eq == std::string::npos) throw std::runtime_error("--set expects key=value, got: " + s);
        json::set_path(cfg, s.substr(0, eq), s.substr(eq + 1));
    }
    return cfg;
}

void write_text(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write " + path);
    out << text;
}

std::string base_dir_of(const std::string& path) {
    if (path.empty()) return "";
    return fs::absolute(path).parent_path().string();
}

void print_brief(const json::Value& r) {
    auto g = [&](std::initializer_list<const char*> p) {
        const json::Value* c = &r;
        for (auto k : p) {
            c = c->find(k);
            if (!c) return 0.0;
        }
        return c->is_number() ? c->as_double() : 0.0;
    };
    std::printf(
        "%-28s ttft p50 %8.2f ms  p95 %8.2f ms  p99 %8.2f ms | token hit %5.1f%% | evictions %6.0f | "
        "rejected %4.0f | wall %.2fs\n",
        (r.get_string("preset").empty() ? r.get_string("name") : r.get_string("preset")).c_str(),
        g({"modeled", "ttft_ms", "p50"}), g({"modeled", "ttft_ms", "p95"}), g({"modeled", "ttft_ms", "p99"}),
        100.0 * g({"cache", "token_hit_rate"}), g({"cache", "evictions"}), g({"modeled", "rejected"}),
        g({"measured", "wall_time_s"}));
}

SimulationResult run_config(const json::Value& cfg_json, const std::string& base_dir,
                            const std::vector<Request>* preloaded = nullptr) {
    auto cfg = SimulationConfig::from_json(cfg_json);
    auto requests = preloaded ? *preloaded : load_requests(cfg, base_dir);
    Simulator sim(std::move(cfg), std::move(requests));
    return sim.run();
}

int cmd_validate(const Args& a) {
    if (a.positional.empty()) throw std::runtime_error("validate: missing config path");
    auto cfg = load_config(a.positional[0], a.sets);
    auto errs = validate_config(cfg);
    if (errs.empty()) {
        auto c = SimulationConfig::from_json(cfg);
        std::printf("OK: %s (%zu workers, %zu tiers, scheduler=%s, eviction=%s, model digest %s)\n", c.name.c_str(),
                    c.workers.size(), c.tiers.size(), to_string(c.scheduler.policy), to_string(c.eviction),
                    c.model.digest().short_hex().c_str());
        return 0;
    }
    std::fprintf(stderr, "INVALID: %zu problem(s)\n", errs.size());
    for (const auto& e : errs) std::fprintf(stderr, "  - %s\n", e.c_str());
    return 2;
}

int finish_run(const Args& a, const SimulationResult& res) {
    if (a.has("--out")) json::write_file(a.get("--out"), res.results);
    if (a.has("--report")) write_text(a.get("--report"), render_report_markdown(res.results));
    if (a.has("--requests-csv")) write_requests_csv(a.get("--requests-csv"), res.requests);
    if (a.has("--state")) json::write_file(a.get("--state"), res.final_state);
    if (!a.has("--quiet")) {
        if (a.has("--out") || a.has("--report"))
            print_brief(res.results);
        else
            std::cout << res.results.dump(2) << "\n";
    }
    return 0;
}

int cmd_simulate(const Args& a) {
    if (a.positional.empty()) throw std::runtime_error("simulate: missing config path");
    auto cfg = load_config(a.positional[0], a.sets);
    if (a.has("--trace")) json::set_path(cfg, "workload.trace", json::Value(a.get("--trace")).dump());
    return finish_run(a, run_config(cfg, base_dir_of(a.positional[0])));
}

int cmd_replay(const Args& a) {
    if (a.positional.empty()) throw std::runtime_error("replay: missing trace path");
    auto cfg = load_config(a.get("--config"), a.sets);
    auto requests = read_trace(a.positional[0]);
    cfg.set("workload", json::parse(R"({"pattern": "trace"})"));
    cfg.find_mut("workload")->set("trace", a.positional[0]);
    return finish_run(a, run_config(cfg, "", &requests));
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, sep))
        if (!item.empty()) out.push_back(item);
    return out;
}

int cmd_compare(const Args& a) {
    auto base = load_config(a.get("--config"), a.sets);
    auto policies = split(a.get("--policies", "no_cache,round_robin,least_queued,prefix,affinity,adaptive"), ',');
    std::vector<Request> requests;
    std::string base_dir = base_dir_of(a.get("--config"));
    if (a.has("--workload")) {
        requests = read_trace(a.get("--workload"));
        base.set("workload", json::Value(json::Object{}));
        base.find_mut("workload")->set("trace", a.get("--workload"));
    } else {
        auto c = SimulationConfig::from_json(base);
        requests = load_requests(c, base_dir);
    }
    json::Value cmp;
    cmp.set("name", base.get_string("name", "comparison"));
    cmp.set("requests", requests.size());
    json::Value runs{json::Array{}};
    for (const auto& p : policies) {
        auto cfg = apply_preset(base, p);
        auto res = run_config(cfg, base_dir, &requests);
        if (!a.has("--quiet")) print_brief(res.results);
        runs.push_back(res.results);
    }
    cmp.set("runs", std::move(runs));
    if (a.has("--out")) json::write_file(a.get("--out"), cmp);
    if (a.has("--report")) write_text(a.get("--report"), render_comparison_markdown(cmp));
    if (!a.has("--out") && !a.has("--report")) std::cout << render_comparison_markdown(cmp);
    return 0;
}

int cmd_report(const Args& a) {
    if (a.positional.empty()) throw std::runtime_error("report: missing results path");
    auto doc = json::parse_file(a.positional[0]);
    std::string fmt = a.get("--format", "markdown");
    std::string text = fmt == "json" ? doc.dump(2) + "\n" : render_markdown(doc);
    if (a.has("--out"))
        write_text(a.get("--out"), text);
    else
        std::cout << text;
    return 0;
}

int cmd_generate(const Args& a) {
    if (a.positional.empty() || !a.has("--out"))
        throw std::runtime_error("generate: usage: generate <config> --out trace.jsonl");
    auto cfg = SimulationConfig::from_json(load_config(a.positional[0], a.sets));
    auto reqs = load_requests(cfg, base_dir_of(a.positional[0]));
    write_trace(a.get("--out"), reqs);
    uint64_t toks = 0;
    for (const auto& r : reqs) toks += r.prompt_tokens();
    std::printf("wrote %zu requests (%llu prompt tokens) to %s\n", reqs.size(), static_cast<unsigned long long>(toks),
                a.get("--out").c_str());
    return 0;
}

const json::Value* find_block(const json::Value& state, const std::string& id, std::string* worker) {
    for (const auto& w : state.as_array())
        for (const auto& b : w.find("blocks")->as_array())
            if (b.get_string("block_id").rfind(id, 0) == 0) {
                if (worker) *worker = w.get_string("worker");
                return &b;
            }
    return nullptr;
}

int cmd_inspect(const Args& a) {
    if (a.positional.size() < 2)
        throw std::runtime_error("inspect: usage: inspect block <id> --state s.json | inspect model <config>");
    if (a.positional[0] == "model") {
        auto cfg = SimulationConfig::from_json(load_config(a.positional[1], a.sets));
        auto j = cfg.model.to_json();
        j.set("block_tokens", cfg.block_tokens);
        j.set("block_bytes", cfg.block_bytes());
        std::cout << j.dump(2) << "\n";
        return 0;
    }
    if (a.positional[0] != "block") throw std::runtime_error("inspect: unknown target " + a.positional[0]);
    if (!a.has("--state"))
        throw std::runtime_error("inspect block requires --state <state.json> (from simulate --state)");
    auto state = json::parse_file(a.get("--state"));
    std::string worker;
    const json::Value* b = find_block(state, a.positional[1], &worker);
    if (!b) {
        std::fprintf(stderr, "block %s not found\n", a.positional[1].c_str());
        return 1;
    }
    json::Value out = b->clone();
    out.set("worker", worker);
    std::cout << out.dump(2) << "\n";
    return 0;
}

int cmd_cache_stats(const Args& a) {
    if (!a.has("--state")) throw std::runtime_error("cache-stats requires --state <state.json>");
    auto state = json::parse_file(a.get("--state"));
    std::printf("%-12s %-8s %-18s %16s %16s %8s %8s\n", "worker", "tier", "kind", "capacity_bytes", "used_bytes",
                "util", "blocks");
    for (const auto& w : state.as_array())
        for (const auto& t : w.find("tiers")->as_array()) {
            double cap = t.get_double("capacity_bytes"), used = t.get_double("used_bytes");
            std::printf("%-12s %-8s %-18s %16.0f %16.0f %7.1f%% %8lld\n", w.get_string("worker").c_str(),
                        t.get_string("tier").c_str(),
                        (t.get_string("kind") + (t.get_bool("modeled") ? " (modeled)" : "")).c_str(), cap, used,
                        cap > 0 ? 100.0 * used / cap : 0.0, static_cast<long long>(t.get_int("blocks")));
        }
    return 0;
}

int cmd_benchmark(const Args& a) {
    if (a.positional.empty() || a.positional[0] != "tiers")
        throw std::runtime_error("benchmark: only 'tiers' is supported");
    TierBenchmarkOptions opt;
    opt.directory = a.get("--dir");
    if (a.has("--ops")) opt.ops = std::stoul(a.get("--ops"));
    if (a.has("--threads")) opt.threads = std::stoul(a.get("--threads"));
    if (a.has("--async-blocks")) opt.async_blocks = std::stoul(a.get("--async-blocks"));
    opt.fsync = a.has("--fsync");
    auto res = run_tier_benchmark(opt);
    if (a.has("--out")) json::write_file(a.get("--out"), res);
    if (a.has("--report")) write_text(a.get("--report"), render_tier_benchmark_markdown(res));
    std::cout << render_tier_benchmark_markdown(res);
    return 0;
}

int cmd_crossover(const Args& a) {
    auto cfg = SimulationConfig::from_json(load_config(a.positional.empty() ? "" : a.positional[0], a.sets));
    auto table = cfg.tier_cost_table();
    std::printf("Modeled restore-vs-recompute crossover (block = %u tokens, %.1f MiB logical KV)\n", cfg.block_tokens,
                static_cast<double>(cfg.block_bytes()) / (1024.0 * 1024.0));
    std::printf("Prefill: %.1f us/token linear + %.6f us/token^2 attention\n\n", cfg.compute.prefill_us_per_token,
                cfg.compute.prefill_attn_us_per_token2);
    std::printf("%-8s %14s %12s %18s %24s\n", "tier", "bandwidth", "latency", "restore us/block", "crossover prefix");
    double prefill_block = cfg.compute.prefill_us(cfg.block_tokens, 0);
    for (const auto& t : cfg.tiers) {
        double r = table.restore_us(t.id, cfg.block_bytes()) + cfg.compute.cache_integration_us_per_block;
        auto x = restore_crossover_tokens(t.id, cfg.block_tokens, cfg.block_bytes(), table, cfg.compute);
        auto show = [](const std::optional<uint64_t>& v) {
            return v ? std::to_string(*v) + " tokens" : std::string("never");
        };
        std::printf("%-8s %11.2f GB/s %9.1f us %18.1f %24s\n", to_string(t.id), t.cost.bandwidth_bytes_per_s / 1e9,
                    t.cost.latency_us, r, show(x).c_str());
    }
    std::printf("\nRecomputing one block from scratch costs %.1f us (more with longer context).\n", prefill_block);
    std::printf(
        "Making room in a full HBM costs %.1f us/block for restored and recomputed blocks alike,\n"
        "so it does not move the crossover.\n",
        table.displacement_us(cfg.block_bytes()));
    return 0;
}

int cmd_journal(const Args& a) {
    if (a.positional.empty()) throw std::runtime_error("journal: missing path");
    auto events = EventJournal::read_all(a.positional[0]);
    PrefixCacheIndex idx;
    std::map<std::string, uint64_t> by_type;
    for (const auto& e : events) {
        idx.apply(e);
        ++by_type[to_string(e.type)];
    }
    auto st = idx.stats();
    std::printf("replayed %zu events -> index with %zu live blocks (applied %llu, stale dropped %llu)\n", events.size(),
                idx.size(), static_cast<unsigned long long>(st.events_applied),
                static_cast<unsigned long long>(st.stale_dropped));
    for (const auto& [k, v] : by_type) std::printf("  %-26s %llu\n", k.c_str(), static_cast<unsigned long long>(v));
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || std::string(argv[1]) == "help" || std::string(argv[1]) == "--help" ||
        std::string(argv[1]) == "-h") {
        std::cout << kUsage;
        for (const auto& p : known_presets()) std::cout << p << " ";
        std::cout << "\n";
        return argc < 2 ? 1 : 0;
    }
    std::string cmd = argv[1];
    try {
        Args a = parse_args(argc, argv, 2);
        if (cmd == "validate") return cmd_validate(a);
        if (cmd == "simulate") return cmd_simulate(a);
        if (cmd == "replay") return cmd_replay(a);
        if (cmd == "compare") return cmd_compare(a);
        if (cmd == "report") return cmd_report(a);
        if (cmd == "generate") return cmd_generate(a);
        if (cmd == "inspect") return cmd_inspect(a);
        if (cmd == "cache-stats") return cmd_cache_stats(a);
        if (cmd == "benchmark") return cmd_benchmark(a);
        if (cmd == "crossover") return cmd_crossover(a);
        if (cmd == "journal") return cmd_journal(a);
        if (cmd == "presets") {
            for (const auto& p : known_presets()) std::cout << p << "\n";
            return 0;
        }
        if (cmd == "version" || cmd == "--version") {
            std::cout << "stateflow " << STATEFLOW_VERSION << (EventJournal::sqlite_available() ? " (sqlite)" : "")
                      << "\n";
            return 0;
        }
        std::fprintf(stderr, "unknown command '%s' (try 'stateflow help')\n", cmd.c_str());
        return 1;
    } catch (const ConfigError& e) {
        std::fprintf(stderr, "configuration error:\n");
        for (const auto& m : e.errors()) std::fprintf(stderr, "  - %s\n", m.c_str());
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
