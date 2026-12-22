// SPDX-License-Identifier: Apache-2.0
// Storage tier abstraction and the four tier implementations.
//
//   SimulatedHBMTier    - modeled accelerator memory (bytes held in RAM, costs modeled)
//   HostMemoryTier      - real process memory (byte buffers)
//   LocalDiskTier       - real files on the local filesystem
//   RemoteTierSimulator - modeled remote/shared storage
//
// Capacity is accounted in *logical* bytes (the KV size the block would have
// on real hardware), which may be larger than the materialized payload held
// by the tier. See docs/memory_hierarchy.md.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "stateflow/hash.hpp"
#include "stateflow/types.hpp"

namespace stateflow {

/// Modeled cost of moving `bytes` in or out of a tier.
struct TierCostModel {
    double latency_us = 0.0;              ///< fixed startup latency per operation
    double bandwidth_bytes_per_s = 1e12;  ///< effective bandwidth
    [[nodiscard]] double transfer_us(uint64_t bytes) const {
        return latency_us +
               (bandwidth_bytes_per_s > 0 ? static_cast<double>(bytes) * 1e6 / bandwidth_bytes_per_s : 0.0);
    }
};

/// Deterministic, thread-safe fault injection for tests and failure scenarios.
class FaultInjector {
public:
    void fail_next_puts(uint32_t n);
    void fail_next_gets(uint32_t n);
    void corrupt_next_puts(uint32_t n);
    void set_probabilities(double put_fail, double get_fail, double corrupt, uint64_t seed);
    bool should_fail_put();
    bool should_fail_get();
    bool should_corrupt_put();

private:
    std::mutex mu_;
    uint32_t fail_puts_ = 0, fail_gets_ = 0, corrupt_puts_ = 0;
    double p_put_ = 0, p_get_ = 0, p_corrupt_ = 0;
    Rng rng_{0xFA017};
};

struct TierStats {
    uint64_t puts = 0, gets = 0, removes = 0, put_failures = 0, get_failures = 0, rejected_capacity = 0;
    uint64_t materialized_bytes_written = 0, materialized_bytes_read = 0;
    uint64_t logical_bytes_written = 0, logical_bytes_read = 0;
    /// Wall-clock time actually spent in put/get (real measurement, ns).
    uint64_t measured_put_ns = 0, measured_get_ns = 0;
};

struct TierConfig {
    TierId id = TierId::HBM;
    std::string kind;             ///< "simulated" | "memory" | "filesystem" | "remote_simulated"
    uint64_t capacity_bytes = 0;  ///< logical capacity
    TierCostModel cost;
    std::filesystem::path path;  ///< filesystem tiers only
    bool fsync = false;          ///< filesystem tiers only
};

class StorageTier {
public:
    explicit StorageTier(TierConfig cfg) : cfg_(std::move(cfg)) {}
    virtual ~StorageTier() = default;
    StorageTier(const StorageTier&) = delete;
    StorageTier& operator=(const StorageTier&) = delete;

    /// Store a payload. `logical_bytes` is charged against capacity.
    /// Fails (returns false) on capacity exhaustion or injected faults.
    virtual bool put(const BlockHash& key, std::span<const std::byte> data, uint64_t logical_bytes) = 0;
    virtual std::optional<std::vector<std::byte>> get(const BlockHash& key) = 0;
    virtual bool remove(const BlockHash& key) = 0;
    [[nodiscard]] virtual bool contains(const BlockHash& key) const = 0;
    /// Drop all contents (e.g., worker crash). Not an error path.
    virtual void clear() = 0;

    [[nodiscard]] TierId id() const { return cfg_.id; }
    [[nodiscard]] const std::string& kind() const { return cfg_.kind; }
    [[nodiscard]] uint64_t capacity_bytes() const { return cfg_.capacity_bytes; }
    [[nodiscard]] uint64_t used_bytes() const { return used_.load(); }
    [[nodiscard]] uint64_t free_bytes() const {
        uint64_t u = used_bytes();
        return u >= cfg_.capacity_bytes ? 0 : cfg_.capacity_bytes - u;
    }
    /// True when costs are modeled rather than measured (HBM and remote tiers).
    [[nodiscard]] virtual bool is_modeled() const = 0;
    [[nodiscard]] const TierCostModel& cost_model() const { return cfg_.cost; }
    [[nodiscard]] const TierConfig& config() const { return cfg_; }
    FaultInjector& faults() { return faults_; }
    [[nodiscard]] TierStats stats() const;
    [[nodiscard]] std::size_t block_count() const;

protected:
    /// Charge capacity for key; returns false if it does not fit.
    bool charge(const BlockHash& key, uint64_t logical_bytes);
    void uncharge(const BlockHash& key);
    void uncharge_all();

    TierConfig cfg_;
    FaultInjector faults_;
    std::atomic<uint64_t> used_{0};
    mutable std::mutex stats_mu_;
    TierStats stats_;
    std::unordered_map<BlockHash, uint64_t, BlockHashHasher> charged_;  // guarded by stats_mu_
};

/// In-memory tier base shared by HBM simulation, host RAM and remote simulation.
class InMemoryTier : public StorageTier {
public:
    using StorageTier::StorageTier;
    bool put(const BlockHash& key, std::span<const std::byte> data, uint64_t logical_bytes) override;
    std::optional<std::vector<std::byte>> get(const BlockHash& key) override;
    bool remove(const BlockHash& key) override;
    [[nodiscard]] bool contains(const BlockHash& key) const override;
    void clear() override;

private:
    mutable std::mutex mu_;
    std::unordered_map<BlockHash, std::vector<std::byte>, BlockHashHasher> data_;
};

class SimulatedHBMTier final : public InMemoryTier {
public:
    explicit SimulatedHBMTier(TierConfig cfg) : InMemoryTier(with_defaults(std::move(cfg))) {}
    [[nodiscard]] bool is_modeled() const override { return true; }
    static TierConfig with_defaults(TierConfig c) {
        c.id = TierId::HBM;
        if (c.kind.empty()) c.kind = "simulated";
        return c;
    }
};

class HostMemoryTier final : public InMemoryTier {
public:
    explicit HostMemoryTier(TierConfig cfg) : InMemoryTier(with_defaults(std::move(cfg))) {}
    [[nodiscard]] bool is_modeled() const override { return false; }
    static TierConfig with_defaults(TierConfig c) {
        c.id = TierId::Host;
        if (c.kind.empty()) c.kind = "memory";
        return c;
    }
};

class RemoteTierSimulator final : public InMemoryTier {
public:
    explicit RemoteTierSimulator(TierConfig cfg) : InMemoryTier(with_defaults(std::move(cfg))) {}
    [[nodiscard]] bool is_modeled() const override { return true; }
    static TierConfig with_defaults(TierConfig c) {
        c.id = TierId::Remote;
        if (c.kind.empty()) c.kind = "remote_simulated";
        return c;
    }
};

/// Real filesystem tier. Each block is one file named by its hash, written
/// atomically (temp file + rename) with owner-only permissions (0600).
class LocalDiskTier final : public StorageTier {
public:
    explicit LocalDiskTier(TierConfig cfg);
    ~LocalDiskTier() override;
    bool put(const BlockHash& key, std::span<const std::byte> data, uint64_t logical_bytes) override;
    std::optional<std::vector<std::byte>> get(const BlockHash& key) override;
    bool remove(const BlockHash& key) override;
    [[nodiscard]] bool contains(const BlockHash& key) const override;
    void clear() override;
    [[nodiscard]] bool is_modeled() const override { return false; }
    [[nodiscard]] std::filesystem::path path_for(const BlockHash& key) const;

private:
    mutable std::mutex mu_;
    std::unordered_map<BlockHash, bool, BlockHashHasher> present_;
};

/// Construct the right tier implementation for a config `kind`.
std::unique_ptr<StorageTier> make_tier(const TierConfig& cfg);

}  // namespace stateflow
