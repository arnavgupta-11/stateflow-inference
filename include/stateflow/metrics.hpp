// SPDX-License-Identifier: Apache-2.0
// Per-request records and summary statistics.
//
// Every number in a results document lives under either "modeled" (derived
// from configured cost models in simulated time) or "measured" (real
// wall-clock / byte counts observed while running). They are never mixed.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "stateflow/json.hpp"
#include "stateflow/scheduler.hpp"
#include "stateflow/types.hpp"

namespace stateflow {

struct RequestRecord {
    uint64_t id = 0;
    Priority priority = Priority::Interactive;
    std::string tenant;
    WorkerId worker = kNoWorker;
    WorkerId decode_worker = kNoWorker;
    SimTimeUs arrival = 0, start = 0, prefill_done = 0, first_token = 0, completion = 0;
    SimTimeUs deadline_us = 0;
    uint64_t prompt_tokens = 0, output_tokens = 0;
    uint64_t local_reused_tokens = 0, peer_reused_tokens = 0, recomputed_tokens = 0;
    uint32_t blocks_requested = 0, blocks_reused = 0, blocks_promoted = 0, blocks_inserted = 0;
    uint32_t index_predicted_blocks = 0;
    double restore_us = 0, p2p_us = 0, prefill_us = 0, decode_us = 0, handoff_us = 0;
    double displacement_us = 0;   ///< making room for newly computed blocks before the first token
    double est_total_us = 0;
    uint64_t restore_bytes = 0, p2p_bytes = 0, handoff_bytes = 0;
    ReuseStrategy planned = ReuseStrategy::Recompute;
    ReuseStrategy executed = ReuseStrategy::Recompute;
    bool stale_index = false;     ///< index promised more than the worker had
    bool fallback = false;        ///< a planned reuse/transfer fell back to recomputation
    bool rejected = false;
    uint32_t attempts = 1;        ///< > 1 when re-dispatched after a worker failure

    [[nodiscard]] double ttft_us() const { return static_cast<double>(first_token - arrival); }
    [[nodiscard]] double e2e_us() const { return static_cast<double>(completion - arrival); }
    [[nodiscard]] double queue_us() const { return static_cast<double>(start - arrival); }
    [[nodiscard]] uint64_t reused_tokens() const { return local_reused_tokens + peer_reused_tokens; }
};

struct Summary {
    std::size_t count = 0;
    double mean = 0, min = 0, max = 0, p50 = 0, p90 = 0, p95 = 0, p99 = 0;
    [[nodiscard]] json::Value to_json(double scale = 1.0) const;
};

/// Nearest-rank percentile summary (values are copied and sorted).
Summary summarize(std::vector<double> values);
double percentile_sorted(const std::vector<double>& sorted, double p);
/// Jain's fairness index over non-negative values (1 = perfectly fair).
double jain_index(const std::vector<double>& values);
/// Coefficient of variation (stddev / mean).
double coefficient_of_variation(const std::vector<double>& values);

}  // namespace stateflow
