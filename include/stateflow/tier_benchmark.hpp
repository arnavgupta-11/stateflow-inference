// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "stateflow/json.hpp"

namespace stateflow {

struct TierBenchmarkOptions {
    std::string directory;  ///< "" = temporary directory, removed afterwards
    std::vector<std::size_t> payload_sizes{4096, 65536, 1 << 20, 8 << 20};
    std::size_t ops = 256;
    std::size_t max_bytes_per_case = 256ULL << 20;
    std::size_t async_blocks = 512;
    std::size_t threads = 4;
    bool fsync = false;
};

/// Measure real put/get latency and throughput of HostMemoryTier and
/// LocalDiskTier, plus asynchronous demotion throughput.
json::Value run_tier_benchmark(const TierBenchmarkOptions& opt);

}  // namespace stateflow
