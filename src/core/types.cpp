// SPDX-License-Identifier: Apache-2.0
#include "stateflow/types.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

namespace stateflow {

const char* to_string(TierId t) {
    switch (t) {
        case TierId::HBM: return "hbm";
        case TierId::Host: return "host";
        case TierId::Disk: return "disk";
        case TierId::Remote: return "remote";
    }
    return "unknown";
}

std::optional<TierId> tier_from_string(std::string_view s) {
    if (s == "hbm" || s == "t0" || s == "T0") return TierId::HBM;
    if (s == "host" || s == "t1" || s == "T1" || s == "dram") return TierId::Host;
    if (s == "disk" || s == "t2" || s == "T2" || s == "ssd") return TierId::Disk;
    if (s == "remote" || s == "t3" || s == "T3") return TierId::Remote;
    return std::nullopt;
}

std::string BlockHash::hex() const {
    std::array<char, 33> buf{};
    std::snprintf(buf.data(), buf.size(), "%016llx%016llx", static_cast<unsigned long long>(hi),
                  static_cast<unsigned long long>(lo));
    return std::string(buf.data(), 32);
}

std::optional<BlockHash> BlockHash::from_hex(std::string_view s) {
    if (s.size() != 32) return std::nullopt;
    auto parse = [](std::string_view part) -> std::optional<uint64_t> {
        uint64_t v = 0;
        for (char c : part) {
            v <<= 4;
            if (c >= '0' && c <= '9')
                v |= static_cast<uint64_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                v |= static_cast<uint64_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                v |= static_cast<uint64_t>(c - 'A' + 10);
            else
                return std::nullopt;
        }
        return v;
    };
    auto hi = parse(s.substr(0, 16));
    auto lo = parse(s.substr(16, 16));
    if (!hi || !lo) return std::nullopt;
    return BlockHash{*hi, *lo};
}

const char* to_string(Priority p) {
    switch (p) {
        case Priority::Interactive: return "interactive";
        case Priority::Agent: return "agent";
        case Priority::Batch: return "batch";
    }
    return "unknown";
}

std::optional<Priority> priority_from_string(std::string_view s) {
    if (s == "interactive") return Priority::Interactive;
    if (s == "agent" || s == "background") return Priority::Agent;
    if (s == "batch") return Priority::Batch;
    return std::nullopt;
}

const char* to_string(WorkerRole r) {
    switch (r) {
        case WorkerRole::Unified: return "unified";
        case WorkerRole::Prefill: return "prefill";
        case WorkerRole::Decode: return "decode";
    }
    return "unknown";
}

std::optional<WorkerRole> role_from_string(std::string_view s) {
    if (s == "unified") return WorkerRole::Unified;
    if (s == "prefill") return WorkerRole::Prefill;
    if (s == "decode") return WorkerRole::Decode;
    return std::nullopt;
}

}  // namespace stateflow
