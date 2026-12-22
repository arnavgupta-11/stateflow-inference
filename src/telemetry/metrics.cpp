// SPDX-License-Identifier: Apache-2.0
#include "stateflow/metrics.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <numeric>
#include <vector>

namespace stateflow {

double percentile_sorted(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    if (p <= 0) return sorted.front();
    if (p >= 100) return sorted.back();
    auto rank = static_cast<std::size_t>(std::ceil(p / 100.0 * static_cast<double>(sorted.size())));
    return sorted[std::max<std::size_t>(rank, 1) - 1];
}

Summary summarize(std::vector<double> v) {
    Summary s;
    s.count = v.size();
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    s.min = v.front();
    s.max = v.back();
    s.mean = std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
    s.p50 = percentile_sorted(v, 50);
    s.p90 = percentile_sorted(v, 90);
    s.p95 = percentile_sorted(v, 95);
    s.p99 = percentile_sorted(v, 99);
    return s;
}

json::Value Summary::to_json(double scale) const {
    json::Value v;
    v.set("count", count);
    v.set("mean", mean * scale);
    v.set("p50", p50 * scale);
    v.set("p90", p90 * scale);
    v.set("p95", p95 * scale);
    v.set("p99", p99 * scale);
    v.set("min", min * scale);
    v.set("max", max * scale);
    return v;
}

double jain_index(const std::vector<double>& values) {
    if (values.empty()) return 1.0;
    double sum = 0, sq = 0;
    for (double x : values) {
        sum += x;
        sq += x * x;
    }
    if (sq == 0) return 1.0;
    return (sum * sum) / (static_cast<double>(values.size()) * sq);
}

double coefficient_of_variation(const std::vector<double>& values) {
    if (values.size() < 2) return 0.0;
    double mean = std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(values.size());
    if (mean == 0) return 0.0;
    double var = 0;
    for (double x : values) var += (x - mean) * (x - mean);
    var /= static_cast<double>(values.size());
    return std::sqrt(var) / mean;
}

}  // namespace stateflow
