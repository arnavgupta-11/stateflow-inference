// SPDX-License-Identifier: Apache-2.0
// Shared helpers for the StateFlow C++ tests.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "stateflow/cache_manager.hpp"
#include "stateflow/hash.hpp"

namespace sftest {

namespace fs = std::filesystem;
using namespace stateflow;

struct TempDir {
    fs::path path;
    TempDir() {
        static std::atomic<uint64_t> n{0};
        path = fs::temp_directory_path() /
               ("sf-test-" + BlockHash{mix64(reinterpret_cast<uintptr_t>(this)) ^ n++, 7}.hex().substr(0, 16));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

inline constexpr uint64_t kBlockBytes = 1000;
inline const BlockHash kModel{0x11, 0x22};

/// Cache with capacities expressed in blocks of kBlockBytes. A count of 0 omits the tier.
inline std::unique_ptr<CacheManager> make_cache(const fs::path& dir, uint64_t hbm_blocks, uint64_t host_blocks,
                                                uint64_t disk_blocks, EventSink* sink = nullptr,
                                                EvictionPolicyKind policy = EvictionPolicyKind::LRU,
                                                WorkerId worker = WorkerId(0)) {
    std::vector<std::unique_ptr<StorageTier>> tiers;
    if (hbm_blocks) {
        TierConfig c;
        c.capacity_bytes = hbm_blocks * kBlockBytes;
        c.cost = {1.0, 1e12};
        tiers.push_back(std::make_unique<SimulatedHBMTier>(c));
    }
    if (host_blocks) {
        TierConfig c;
        c.capacity_bytes = host_blocks * kBlockBytes;
        c.cost = {10.0, 25e9};
        tiers.push_back(std::make_unique<HostMemoryTier>(c));
    }
    if (disk_blocks) {
        TierConfig c;
        c.capacity_bytes = disk_blocks * kBlockBytes;
        c.cost = {80.0, 3e9};
        c.path = dir / ("w" + std::to_string(worker.value));
        tiers.push_back(std::make_unique<LocalDiskTier>(c));
    }
    CacheManagerConfig cfg;
    cfg.worker = worker;
    cfg.eviction = policy;
    return std::make_unique<CacheManager>(cfg, std::move(tiers), sink);
}

inline BlockHash H(uint64_t i) {
    return BlockHash{0xABCD, i};
}

inline KVBlockMetadata meta(const BlockHash& h, const BlockHash& parent = {}, uint32_t depth = 0,
                            const std::string& tenant = "t0") {
    KVBlockMetadata m;
    m.hash = h;
    m.parent = parent;
    m.model_digest = kModel;
    m.tenant_id = tenant;
    m.depth = depth;
    m.token_start = depth * 64ULL;
    m.token_count = 64;
    m.payload_bytes = kBlockBytes;
    return m;
}

inline std::vector<std::byte> payload(const BlockHash& h, std::size_t n = 256) {
    return make_synthetic_payload(h, n);
}

/// Insert a chain H(base) -> H(base+1) -> ... of n blocks.
inline std::vector<BlockHash> insert_chain(CacheManager& c, uint64_t base, std::size_t n, SimTimeUs now = 0,
                                           TierId tier = TierId::HBM) {
    std::vector<BlockHash> out;
    BlockHash parent{};
    for (std::size_t i = 0; i < n; ++i) {
        BlockHash h = H(base + i);
        c.insert(meta(h, parent, static_cast<uint32_t>(i)), payload(h), now, tier);
        out.push_back(h);
        parent = h;
    }
    return out;
}

}  // namespace sftest
