// SPDX-License-Identifier: Apache-2.0
#include "stateflow/storage_tier.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <unistd.h>

#include <sys/stat.h>
#define STATEFLOW_POSIX 1
#endif

namespace stateflow {

namespace {
using Clock = std::chrono::steady_clock;
uint64_t elapsed_ns(Clock::time_point start) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
}
}  // namespace

// ---------------- FaultInjector ----------------

void FaultInjector::fail_next_puts(uint32_t n) {
    std::lock_guard lk(mu_);
    fail_puts_ = n;
}
void FaultInjector::fail_next_gets(uint32_t n) {
    std::lock_guard lk(mu_);
    fail_gets_ = n;
}
void FaultInjector::corrupt_next_puts(uint32_t n) {
    std::lock_guard lk(mu_);
    corrupt_puts_ = n;
}
void FaultInjector::set_probabilities(double put_fail, double get_fail, double corrupt, uint64_t seed) {
    std::lock_guard lk(mu_);
    p_put_ = put_fail;
    p_get_ = get_fail;
    p_corrupt_ = corrupt;
    rng_ = Rng(seed);
}
bool FaultInjector::should_fail_put() {
    std::lock_guard lk(mu_);
    if (fail_puts_ > 0) {
        --fail_puts_;
        return true;
    }
    return rng_.bernoulli(p_put_);
}
bool FaultInjector::should_fail_get() {
    std::lock_guard lk(mu_);
    if (fail_gets_ > 0) {
        --fail_gets_;
        return true;
    }
    return rng_.bernoulli(p_get_);
}
bool FaultInjector::should_corrupt_put() {
    std::lock_guard lk(mu_);
    if (corrupt_puts_ > 0) {
        --corrupt_puts_;
        return true;
    }
    return rng_.bernoulli(p_corrupt_);
}

// ---------------- StorageTier ----------------

TierStats StorageTier::stats() const {
    std::lock_guard lk(stats_mu_);
    return stats_;
}

std::size_t StorageTier::block_count() const {
    std::lock_guard lk(stats_mu_);
    return charged_.size();
}

bool StorageTier::charge(const BlockHash& key, uint64_t logical_bytes) {
    std::lock_guard lk(stats_mu_);
    uint64_t existing = 0;
    if (auto it = charged_.find(key); it != charged_.end()) existing = it->second;
    uint64_t used = used_.load();
    if (used - existing + logical_bytes > cfg_.capacity_bytes) {
        ++stats_.rejected_capacity;
        return false;
    }
    charged_[key] = logical_bytes;
    used_.store(used - existing + logical_bytes);
    return true;
}

void StorageTier::uncharge(const BlockHash& key) {
    std::lock_guard lk(stats_mu_);
    if (auto it = charged_.find(key); it != charged_.end()) {
        used_.fetch_sub(it->second);
        charged_.erase(it);
    }
}

void StorageTier::uncharge_all() {
    std::lock_guard lk(stats_mu_);
    charged_.clear();
    used_.store(0);
}

// ---------------- InMemoryTier ----------------

bool InMemoryTier::put(const BlockHash& key, std::span<const std::byte> data, uint64_t logical_bytes) {
    auto start = Clock::now();
    if (faults_.should_fail_put()) {
        std::lock_guard lk(stats_mu_);
        ++stats_.put_failures;
        return false;
    }
    if (!charge(key, logical_bytes)) return false;
    std::vector<std::byte> copy(data.begin(), data.end());
    if (!copy.empty() && faults_.should_corrupt_put()) copy[copy.size() / 2] ^= std::byte{0x5A};
    {
        std::lock_guard lk(mu_);
        data_[key] = std::move(copy);
    }
    std::lock_guard lk(stats_mu_);
    ++stats_.puts;
    stats_.materialized_bytes_written += data.size();
    stats_.logical_bytes_written += logical_bytes;
    stats_.measured_put_ns += elapsed_ns(start);
    return true;
}

std::optional<std::vector<std::byte>> InMemoryTier::get(const BlockHash& key) {
    auto start = Clock::now();
    if (faults_.should_fail_get()) {
        std::lock_guard lk(stats_mu_);
        ++stats_.get_failures;
        return std::nullopt;
    }
    std::optional<std::vector<std::byte>> out;
    {
        std::lock_guard lk(mu_);
        auto it = data_.find(key);
        if (it == data_.end()) return std::nullopt;
        out = it->second;
    }
    std::lock_guard lk(stats_mu_);
    ++stats_.gets;
    stats_.materialized_bytes_read += out->size();
    if (auto c = charged_.find(key); c != charged_.end()) stats_.logical_bytes_read += c->second;
    stats_.measured_get_ns += elapsed_ns(start);
    return out;
}

bool InMemoryTier::remove(const BlockHash& key) {
    bool erased = false;
    {
        std::lock_guard lk(mu_);
        erased = data_.erase(key) > 0;
    }
    if (erased) {
        uncharge(key);
        std::lock_guard lk(stats_mu_);
        ++stats_.removes;
    }
    return erased;
}

bool InMemoryTier::contains(const BlockHash& key) const {
    std::lock_guard lk(mu_);
    return data_.count(key) > 0;
}

void InMemoryTier::clear() {
    {
        std::lock_guard lk(mu_);
        data_.clear();
    }
    uncharge_all();
}

// ---------------- LocalDiskTier ----------------

LocalDiskTier::LocalDiskTier(TierConfig cfg)
    : StorageTier([&] {
          cfg.id = TierId::Disk;
          if (cfg.kind.empty()) cfg.kind = "filesystem";
          if (cfg.path.empty()) throw std::invalid_argument("LocalDiskTier requires a path");
          return std::move(cfg);
      }()) {
    std::filesystem::create_directories(cfg_.path);
#ifdef STATEFLOW_POSIX
    ::chmod(cfg_.path.c_str(), 0700);  // payloads are derived from prompts: owner-only
#endif
}

LocalDiskTier::~LocalDiskTier() = default;

std::filesystem::path LocalDiskTier::path_for(const BlockHash& key) const {
    std::string hex = key.hex();
    return cfg_.path / hex.substr(0, 2) / (hex + ".kv");
}

bool LocalDiskTier::put(const BlockHash& key, std::span<const std::byte> data, uint64_t logical_bytes) {
    auto start = Clock::now();
    if (faults_.should_fail_put()) {
        std::lock_guard lk(stats_mu_);
        ++stats_.put_failures;
        return false;
    }
    if (!charge(key, logical_bytes)) return false;
    std::vector<std::byte> copy;
    std::span<const std::byte> to_write = data;
    if (!data.empty() && faults_.should_corrupt_put()) {
        copy.assign(data.begin(), data.end());
        copy[copy.size() / 2] ^= std::byte{0x5A};
        to_write = copy;
    }
    const auto final_path = path_for(key);
    const auto tmp_path = final_path.string() + ".tmp";
    std::error_code ec;
    std::filesystem::create_directories(final_path.parent_path(), ec);
    bool ok = false;
#ifdef STATEFLOW_POSIX
    int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        const char* p = reinterpret_cast<const char*>(to_write.data());
        std::size_t left = to_write.size();
        ok = true;
        while (left > 0) {
            ssize_t n = ::write(fd, p, left);
            if (n <= 0) {
                ok = false;
                break;
            }
            p += n;
            left -= static_cast<std::size_t>(n);
        }
        if (ok && cfg_.fsync) ok = ::fsync(fd) == 0;
        ok = (::close(fd) == 0) && ok;
    }
#else
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(to_write.data()), static_cast<std::streamsize>(to_write.size()));
        ok = static_cast<bool>(out);
    }
#endif
    if (ok) {
        std::filesystem::rename(tmp_path, final_path, ec);
        ok = !ec;
    }
    if (!ok) {
        std::filesystem::remove(tmp_path, ec);
        uncharge(key);
        std::lock_guard lk(stats_mu_);
        ++stats_.put_failures;
        return false;
    }
    {
        std::lock_guard lk(mu_);
        present_[key] = true;
    }
    std::lock_guard lk(stats_mu_);
    ++stats_.puts;
    stats_.materialized_bytes_written += data.size();
    stats_.logical_bytes_written += logical_bytes;
    stats_.measured_put_ns += elapsed_ns(start);
    return true;
}

std::optional<std::vector<std::byte>> LocalDiskTier::get(const BlockHash& key) {
    auto start = Clock::now();
    if (faults_.should_fail_get()) {
        std::lock_guard lk(stats_mu_);
        ++stats_.get_failures;
        return std::nullopt;
    }
    {
        std::lock_guard lk(mu_);
        if (!present_.count(key)) return std::nullopt;
    }
    std::ifstream in(path_for(key), std::ios::binary | std::ios::ate);
    if (!in) {
        std::lock_guard lk(stats_mu_);
        ++stats_.get_failures;
        return std::nullopt;
    }
    auto size = static_cast<std::size_t>(in.tellg());
    in.seekg(0);
    std::vector<std::byte> out(size);
    in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size));
    if (!in) {
        std::lock_guard lk(stats_mu_);
        ++stats_.get_failures;
        return std::nullopt;
    }
    std::lock_guard lk(stats_mu_);
    ++stats_.gets;
    stats_.materialized_bytes_read += size;
    if (auto c = charged_.find(key); c != charged_.end()) stats_.logical_bytes_read += c->second;
    stats_.measured_get_ns += elapsed_ns(start);
    return out;
}

bool LocalDiskTier::remove(const BlockHash& key) {
    {
        std::lock_guard lk(mu_);
        if (present_.erase(key) == 0) return false;
    }
    std::error_code ec;
    std::filesystem::remove(path_for(key), ec);
    uncharge(key);
    std::lock_guard lk(stats_mu_);
    ++stats_.removes;
    return true;
}

bool LocalDiskTier::contains(const BlockHash& key) const {
    std::lock_guard lk(mu_);
    return present_.count(key) > 0;
}

void LocalDiskTier::clear() {
    std::vector<BlockHash> keys;
    {
        std::lock_guard lk(mu_);
        for (auto& [k, _] : present_) keys.push_back(k);
        present_.clear();
    }
    std::error_code ec;
    for (const auto& k : keys) std::filesystem::remove(path_for(k), ec);
    uncharge_all();
}

std::unique_ptr<StorageTier> make_tier(const TierConfig& cfg) {
    if (cfg.kind == "simulated" || cfg.kind == "simulated_hbm") return std::make_unique<SimulatedHBMTier>(cfg);
    if (cfg.kind == "memory" || cfg.kind == "host") return std::make_unique<HostMemoryTier>(cfg);
    if (cfg.kind == "filesystem" || cfg.kind == "disk") return std::make_unique<LocalDiskTier>(cfg);
    if (cfg.kind == "remote_simulated" || cfg.kind == "remote") return std::make_unique<RemoteTierSimulator>(cfg);
    throw std::invalid_argument("unknown tier kind: " + cfg.kind);
}

}  // namespace stateflow
