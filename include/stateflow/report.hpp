// SPDX-License-Identifier: Apache-2.0
// Markdown reports from results documents.
#pragma once

#include <string>

#include "stateflow/json.hpp"

namespace stateflow {

/// Report for a single simulation results document.
std::string render_report_markdown(const json::Value& results);
/// Side-by-side table for a comparison document ({"runs": [results...]}).
std::string render_comparison_markdown(const json::Value& comparison);
/// Report for `stateflow benchmark tiers` output.
std::string render_tier_benchmark_markdown(const json::Value& bench);

/// Dispatch on the document shape.
std::string render_markdown(const json::Value& doc);

}  // namespace stateflow
