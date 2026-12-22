// SPDX-License-Identifier: Apache-2.0
// Deterministic discrete-event simulation of a multi-worker inference cluster.
//
// Simulated time advances only through modeled costs, so a fixed seed and
// trace reproduce identical *modeled* results. Tier I/O for host-memory and
// disk tiers is nevertheless real (real bytes, real files, checksummed) and
// its wall-clock cost is reported separately under "measured".
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "stateflow/cache_index.hpp"
#include "stateflow/config.hpp"
#include "stateflow/metrics.hpp"
#include "stateflow/request.hpp"

namespace stateflow {

struct SimulationResult {
    json::Value results;               ///< summary document (see docs/benchmarking.md)
    std::vector<RequestRecord> requests;
    json::Value final_state;           ///< per-worker cache snapshot (for `inspect`)
};

/// Generate the configured workload, or load the configured trace file.
std::vector<Request> load_requests(const SimulationConfig& cfg, const std::string& base_dir = "");

class Simulator {
public:
    Simulator(SimulationConfig cfg, std::vector<Request> requests);
    ~Simulator();
    Simulator(const Simulator&) = delete;
    Simulator& operator=(const Simulator&) = delete;

    SimulationResult run();

    // Introspection for tests.
    [[nodiscard]] std::size_t worker_count() const;
    CacheManager& cache(std::size_t worker_index);
    PrefixCacheIndex& index();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Write per-request records as CSV.
void write_requests_csv(const std::string& path, const std::vector<RequestRecord>& records);

}  // namespace stateflow
