// SPDX-License-Identifier: Apache-2.0
// Core vocabulary types shared by every StateFlow subsystem.
#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace stateflow {

/// Simulated time in microseconds. All modeled latencies use this unit.
using SimTimeUs = int64_t;

/// Strongly typed integral identifier. Prevents mixing worker ids with
/// request ids (or raw integers) at compile time.
template <class Tag, class T = uint32_t>
struct StrongId {
    T value{};
    constexpr StrongId() = default;
    constexpr explicit StrongId(T v) : value(v) {}
    constexpr auto operator<=>(const StrongId&) const = default;
};

struct WorkerTag {};
struct RequestTag {};
using WorkerId = StrongId<WorkerTag, uint32_t>;
using RequestId = StrongId<RequestTag, uint64_t>;

inline constexpr WorkerId kNoWorker{UINT32_MAX};

/// Memory tiers, ordered fastest to slowest.
enum class TierId : uint8_t { HBM = 0, Host = 1, Disk = 2, Remote = 3 };
inline constexpr std::size_t kNumTiers = 4;

const char* to_string(TierId t);
std::optional<TierId> tier_from_string(std::string_view s);
inline constexpr std::size_t tier_index(TierId t) { return static_cast<std::size_t>(t); }

/// 128-bit content identifier for a KV block. This is an identifier, NOT a
/// cryptographic digest and NOT encryption (see docs/cache_identity.md).
struct BlockHash {
    uint64_t hi = 0;
    uint64_t lo = 0;
    constexpr auto operator<=>(const BlockHash&) const = default;
    [[nodiscard]] constexpr bool empty() const { return hi == 0 && lo == 0; }
    [[nodiscard]] std::string hex() const;
    [[nodiscard]] std::string short_hex() const { return hex().substr(0, 12); }
    static std::optional<BlockHash> from_hex(std::string_view s);
};

struct BlockHashHasher {
    std::size_t operator()(const BlockHash& h) const noexcept {
        return static_cast<std::size_t>(h.lo ^ (h.hi * 0x9E3779B97F4A7C15ULL));
    }
};

/// Request priority classes, ordered most to least latency-sensitive.
enum class Priority : uint8_t { Interactive = 0, Agent = 1, Batch = 2 };
const char* to_string(Priority p);
std::optional<Priority> priority_from_string(std::string_view s);

/// Worker role for prefill/decode disaggregation.
enum class WorkerRole : uint8_t { Unified = 0, Prefill = 1, Decode = 2 };
const char* to_string(WorkerRole r);
std::optional<WorkerRole> role_from_string(std::string_view s);

}  // namespace stateflow

template <class Tag, class T>
struct std::hash<stateflow::StrongId<Tag, T>> {
    std::size_t operator()(const stateflow::StrongId<Tag, T>& id) const noexcept {
        return std::hash<T>{}(id.value);
    }
};

template <>
struct std::hash<stateflow::BlockHash> {
    std::size_t operator()(const stateflow::BlockHash& h) const noexcept {
        return stateflow::BlockHashHasher{}(h);
    }
};
