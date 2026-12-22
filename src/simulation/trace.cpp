// SPDX-License-Identifier: Apache-2.0
#include "stateflow/trace.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <fstream>
#include <ios>
#include <stdexcept>
#include <string>
#include <vector>

namespace stateflow {

std::vector<Request> read_trace(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open trace " + path);
    std::vector<Request> out;
    std::string line;
    std::size_t lineno = 0;
    while (std::getline(in, line)) {
        ++lineno;
        auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#') continue;
        try {
            out.push_back(Request::from_json(json::parse(line)));
        } catch (const std::exception& e) {
            throw std::runtime_error(path + ":" + std::to_string(lineno) + ": " + e.what());
        }
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const Request& a, const Request& b) { return a.arrival_us < b.arrival_us; });
    return out;
}

void write_trace(const std::string& path, const std::vector<Request>& requests) {
    std::ofstream out(path, std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write trace " + path);
    for (const auto& r : requests) out << r.to_json().dump() << '\n';
}

}  // namespace stateflow
