// SPDX-License-Identifier: Apache-2.0
// Workload traces (JSON lines) and the built-in deterministic workload generator.
#pragma once

#include <optional>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "stateflow/json.hpp"
#include "stateflow/request.hpp"

namespace stateflow {

/// Read a JSONL trace: one request object per line; blank lines and lines
/// starting with '#' are ignored. Requests are sorted by arrival time.
std::vector<Request> read_trace(const std::string& path);
void write_trace(const std::string& path, const std::vector<Request>& requests);

/// Workload patterns A-H from the project specification.
enum class WorkloadPattern {
    SharedPrefix,   ///< A: many requests share a long system prompt
    MultiTurn,      ///< B: conversations repeatedly extend their own history
    Agent,          ///< C: workflows reuse instructions + document context
    LongContext,    ///< D: very long prompts, partial document reuse
    Burst,          ///< E: shared-prefix traffic in on/off bursts
    Thrashing,      ///< F: many unrelated prefixes, working set > capacity
    WorkerFailure,  ///< G: shared-prefix traffic (pair with configured faults)
    MixedPriority,  ///< H: interactive requests mixed with background batch work
};
const char* to_string(WorkloadPattern p);
std::optional<WorkloadPattern> pattern_from_string(std::string_view s);

struct WorkloadSpec {
    WorkloadPattern pattern = WorkloadPattern::SharedPrefix;
    uint64_t seed = 42;
    uint32_t request_count = 1000;
    std::string arrival = "poisson";  ///< poisson | uniform | bursty
    double rate_rps = 10.0;
    double burst_rate_rps = 100.0;
    double burst_on_s = 2.0;
    double burst_off_s = 8.0;
    uint32_t tenants = 1;
    bool cross_tenant_sharing = false;
    uint32_t num_prefixes = 8;
    uint32_t prefix_tokens = 2048;
    double zipf_s = 1.1;
    uint32_t suffix_tokens_min = 64, suffix_tokens_max = 512;
    uint32_t output_tokens_min = 32, output_tokens_max = 256;
    uint32_t turns = 6;
    double think_time_s = 5.0;
    uint32_t documents = 16;
    uint32_t document_tokens = 4096;
    uint32_t long_tokens_min = 8192, long_tokens_max = 32768;
    double interactive_fraction = 0.7;
    SimTimeUs interactive_deadline_us = 2'000'000;

    static WorkloadSpec from_json(const json::Value& v, uint64_t default_seed);
    [[nodiscard]] json::Value to_json() const;
};

std::vector<Request> generate_workload(const WorkloadSpec& spec);

}  // namespace stateflow
