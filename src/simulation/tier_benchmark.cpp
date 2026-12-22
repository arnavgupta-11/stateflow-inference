// SPDX-License-Identifier: Apache-2.0
// Real (measured) micro-benchmark of the host-memory and filesystem tiers and
// of the asynchronous transfer engine.
#include "stateflow/tier_benchmark.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <ratio>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "stateflow/metrics.hpp"
#include "stateflow/transfer_engine.hpp"

namespace stateflow {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
double us_since(Clock::time_point t) {
    return std::chrono::duration<double, std::micro>(Clock::now() - t).count();
}

json::Value bench_tier(StorageTier& tier, std::size_t payload, std::size_t ops) {
    std::vector<double> put_us, get_us;
    std::vector<BlockHash> keys;
    keys.reserve(ops);
    auto data = make_synthetic_payload(BlockHash{1, 2}, payload);
    for (std::size_t i = 0; i < ops; ++i) keys.push_back(BlockHash{0xBE7C, i + 1});
    auto t_all = Clock::now();
    for (const auto& k : keys) {
        auto t = Clock::now();
        tier.put(k, data, payload);
        put_us.push_back(us_since(t));
    }
    double write_s = us_since(t_all) / 1e6;
    t_all = Clock::now();
    uint64_t checksum_sink = 0;
    for (const auto& k : keys) {
        auto t = Clock::now();
        auto got = tier.get(k);
        get_us.push_back(us_since(t));
        if (got)
            checksum_sink += crc32c(std::span<const std::byte>(got->data(), std::min<std::size_t>(got->size(), 64)));
    }
    double read_s = us_since(t_all) / 1e6;
    for (const auto& k : keys) tier.remove(k);
    json::Value r;
    r.set("tier", to_string(tier.id()));
    r.set("kind", tier.kind());
    r.set("payload_bytes", payload);
    r.set("ops", ops);
    r.set("put_us", summarize(put_us).to_json());
    r.set("get_us", summarize(get_us).to_json());
    double mb = static_cast<double>(payload * ops) / (1024.0 * 1024.0);
    r.set("write_mb_s", write_s > 0 ? mb / write_s : 0.0);
    r.set("read_mb_s", read_s > 0 ? mb / read_s : 0.0);
    r.set("checksum_sink", static_cast<int64_t>(checksum_sink & 0xFFFF));
    return r;
}
}  // namespace

json::Value run_tier_benchmark(const TierBenchmarkOptions& opt) {
    fs::path dir = opt.directory.empty() ? fs::temp_directory_path() / "stateflow-tier-bench" : fs::path(opt.directory);
    fs::create_directories(dir);
    json::Value out;
    out.set("benchmark", "tiers");
    out.set("note", "Measured wall-clock on this machine (host RAM and local filesystem).");
    json::Value results{json::Array{}};
    for (std::size_t size : opt.payload_sizes) {
        std::size_t ops = std::max<std::size_t>(8, std::min<std::size_t>(opt.ops, (opt.max_bytes_per_case / size)));
        TierConfig hc;
        hc.capacity_bytes = UINT64_MAX / 2;
        HostMemoryTier host(hc);
        results.push_back(bench_tier(host, size, ops));
        TierConfig dc;
        dc.capacity_bytes = UINT64_MAX / 2;
        dc.path = dir / ("disk-" + std::to_string(size));
        dc.fsync = opt.fsync;
        LocalDiskTier disk(dc);
        results.push_back(bench_tier(disk, size, ops));
        fs::remove_all(dc.path);
    }
    out.set("results", std::move(results));

    // Async demotion throughput through the transfer engine.
    {
        const std::size_t payload = 64 * 1024;
        const std::size_t blocks = opt.async_blocks;
        std::vector<std::unique_ptr<StorageTier>> tiers;
        TierConfig h;
        h.id = TierId::Host;
        h.kind = "memory";
        h.capacity_bytes = UINT64_MAX / 4;
        TierConfig d;
        d.id = TierId::Disk;
        d.kind = "filesystem";
        d.capacity_bytes = UINT64_MAX / 4;
        d.path = dir / "async";
        tiers.push_back(make_tier(h));
        tiers.push_back(make_tier(d));
        CacheManagerConfig cc;
        CacheManager cm(cc, std::move(tiers));
        std::vector<BlockHash> keys;
        for (std::size_t i = 0; i < blocks; ++i) {
            KVBlockMetadata m;
            m.hash = BlockHash{0xA5C, i + 1};
            m.payload_bytes = payload;
            cm.insert(m, make_synthetic_payload(m.hash, payload), 0, TierId::Host);
            keys.push_back(m.hash);
        }
        TransferEngine eng(opt.threads, blocks * 2);
        auto t = Clock::now();
        for (const auto& k : keys) {
            eng.submit(TransferTask{&cm, k, TierId::Disk, 1, 0});
            eng.submit(TransferTask{&cm, k, TierId::Disk, 1, 0});  // duplicate: coalesced
        }
        eng.wait_idle();
        double ms = us_since(t) / 1000.0;
        auto st = eng.stats();
        json::Value a;
        a.set("threads", opt.threads);
        a.set("blocks", blocks);
        a.set("payload_bytes", payload);
        a.set("wall_ms", ms);
        a.set("blocks_per_s", ms > 0 ? static_cast<double>(blocks) / (ms / 1000.0) : 0.0);
        a.set("completed", st.completed);
        a.set("failed", st.failed);
        a.set("coalesced", st.coalesced);
        out.set("async_demotion", std::move(a));
        cm.reset();
    }
    std::error_code ec;
    if (opt.directory.empty()) fs::remove_all(dir, ec);
    return out;
}

}  // namespace stateflow
