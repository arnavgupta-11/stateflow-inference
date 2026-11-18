// SPDX-License-Identifier: Apache-2.0
// Deterministic, platform-independent hashing, checksums and random numbers.
//
// The standard library's distributions (std::uniform_int_distribution, ...)
// are implementation-defined and produce different sequences on libc++ (macOS)
// and libstdc++ (Linux). StateFlow therefore ships its own generators so that a
// fixed seed reproduces the same workload on every supported platform.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "stateflow/types.hpp"

namespace stateflow {

/// SplitMix64 finalizer: a fast, well-distributed 64-bit mixing function.
constexpr uint64_t mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

/// Streaming 128-bit non-cryptographic hasher used for block identity.
/// Two independently seeded 64-bit lanes are combined; the output is stable
/// across platforms and compilers.
class Hasher128 {
public:
    explicit Hasher128(uint64_t seed = 0);
    Hasher128& update(const void* data, std::size_t len);
    Hasher128& update_u64(uint64_t v);
    Hasher128& update_u32(uint32_t v) { return update_u64(v); }
    /// Length-prefixed so that ("ab","c") != ("a","bc").
    Hasher128& update_str(std::string_view s);
    Hasher128& update_hash(const BlockHash& h) { return update_u64(h.hi).update_u64(h.lo); }
    [[nodiscard]] BlockHash finish() const;

private:
    void absorb(uint64_t w);
    uint64_t a_;
    uint64_t b_;
    uint64_t count_ = 0;
    uint64_t buf_ = 0;
    unsigned buf_len_ = 0;
};

/// CRC-32C (Castagnoli) checksum used to validate payload integrity.
uint32_t crc32c(std::span<const std::byte> data, uint32_t seed = 0);

/// Deterministic pseudo-random generator (SplitMix64 stream).
class Rng {
public:
    explicit Rng(uint64_t seed) : state_(seed) {}
    uint64_t next_u64() {
        state_ += 0x9E3779B97F4A7C15ULL;
        uint64_t z = state_;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    /// Uniform double in [0, 1).
    double uniform() { return static_cast<double>(next_u64() >> 11) * 0x1.0p-53; }
    /// Uniform integer in [lo, hi] (inclusive).
    int64_t uniform_int(int64_t lo, int64_t hi);
    /// Exponential with the given mean.
    double exponential(double mean);
    bool bernoulli(double p) { return p > 0.0 && uniform() < p; }
    /// Derive an independent child stream.
    Rng fork(uint64_t salt) { return Rng(mix64(next_u64() ^ mix64(salt))); }

private:
    uint64_t state_;
};

/// Zipf sampler over ranks [0, n) using a precomputed CDF.
class ZipfSampler {
public:
    ZipfSampler(std::size_t n, double s);
    std::size_t sample(Rng& rng) const;
    [[nodiscard]] std::size_t size() const { return cdf_.size(); }

private:
    std::vector<double> cdf_;
};

/// Deterministic synthetic token at position i of a segment with `seed`.
inline uint32_t synthetic_token(uint64_t seed, uint64_t i, uint32_t vocab = 32000) {
    return static_cast<uint32_t>(mix64(mix64(seed) ^ (i * 0xD1B54A32D192ED03ULL)) % vocab);
}

/// Fill a deterministic synthetic KV payload for a block.
std::vector<std::byte> make_synthetic_payload(const BlockHash& h, std::size_t bytes);

}  // namespace stateflow
