// SPDX-License-Identifier: Apache-2.0
#include "stateflow/hash.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace stateflow {

namespace {
constexpr uint64_t kSeedA = 0x243F6A8885A308D3ULL;  // pi
constexpr uint64_t kSeedB = 0x13198A2E03707344ULL;
constexpr uint64_t kMulA = 0x9FB21C651E98DF25ULL;
constexpr uint64_t kMulB = 0xC2B2AE3D27D4EB4FULL;

constexpr uint64_t rotl(uint64_t x, int r) {
    return (x << r) | (x >> (64 - r));
}

constexpr std::array<uint32_t, 256> make_crc_table() {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1U) ? (0x82F63B78U ^ (c >> 1)) : (c >> 1);
        t[i] = c;
    }
    return t;
}
constexpr auto kCrcTable = make_crc_table();
}  // namespace

Hasher128::Hasher128(uint64_t seed) : a_(kSeedA ^ mix64(seed)), b_(kSeedB ^ mix64(~seed)) {}

void Hasher128::absorb(uint64_t w) {
    a_ = rotl(a_ ^ mix64(w + kSeedB), 27) * kMulA + 0x52DCE729ULL;
    b_ = rotl(b_ + mix64(w ^ kSeedA), 31) * kMulB ^ (a_ >> 17);
    ++count_;
}

Hasher128& Hasher128::update(const void* data, std::size_t len) {
    const auto* p = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < len; ++i) {
        buf_ |= static_cast<uint64_t>(p[i]) << (8 * buf_len_);
        if (++buf_len_ == 8) {
            absorb(buf_);
            buf_ = 0;
            buf_len_ = 0;
        }
    }
    return *this;
}

Hasher128& Hasher128::update_u64(uint64_t v) {
    // Flush any partial bytes first so word and byte updates do not alias.
    if (buf_len_ != 0) {
        absorb(buf_ ^ (0xFFULL << 56) ^ buf_len_);
        buf_ = 0;
        buf_len_ = 0;
    }
    absorb(v);
    return *this;
}

Hasher128& Hasher128::update_str(std::string_view s) {
    update_u64(0x5354520000000000ULL ^ s.size());
    update(s.data(), s.size());
    return update_u64(0);  // terminator flushes the tail
}

BlockHash Hasher128::finish() const {
    uint64_t a = a_;
    uint64_t b = b_;
    if (buf_len_ != 0) {
        uint64_t w = buf_ ^ (0xEEULL << 56) ^ buf_len_;
        a = rotl(a ^ mix64(w + kSeedB), 27) * kMulA + 0x52DCE729ULL;
        b = rotl(b + mix64(w ^ kSeedA), 31) * kMulB ^ (a >> 17);
    }
    uint64_t hi = mix64(a ^ rotl(b, 13) ^ count_);
    uint64_t lo = mix64(b ^ rotl(a, 41) ^ (count_ * kMulB));
    if (hi == 0 && lo == 0) lo = 1;  // reserve all-zero as "no hash"
    return BlockHash{hi, lo};
}

uint32_t crc32c(std::span<const std::byte> data, uint32_t seed) {
    uint32_t crc = ~seed;
    for (std::byte b : data) {
        crc = kCrcTable[(crc ^ static_cast<uint8_t>(b)) & 0xFFU] ^ (crc >> 8);
    }
    return ~crc;
}

int64_t Rng::uniform_int(int64_t lo, int64_t hi) {
    if (hi <= lo) return lo;
    uint64_t span = static_cast<uint64_t>(hi - lo) + 1;
    return lo + static_cast<int64_t>(next_u64() % span);
}

double Rng::exponential(double mean) {
    double u = uniform();
    return -mean * std::log1p(-u);
}

ZipfSampler::ZipfSampler(std::size_t n, double s) {
    cdf_.resize(std::max<std::size_t>(n, 1));
    double sum = 0;
    for (std::size_t i = 0; i < cdf_.size(); ++i) {
        sum += 1.0 / std::pow(static_cast<double>(i + 1), s);
        cdf_[i] = sum;
    }
    for (auto& v : cdf_) v /= sum;
}

std::size_t ZipfSampler::sample(Rng& rng) const {
    double u = rng.uniform();
    auto it = std::lower_bound(cdf_.begin(), cdf_.end(), u);
    if (it == cdf_.end()) return cdf_.size() - 1;
    return static_cast<std::size_t>(it - cdf_.begin());
}

std::vector<std::byte> make_synthetic_payload(const BlockHash& h, std::size_t bytes) {
    std::vector<std::byte> out(bytes);
    Rng rng(h.hi ^ rotl(h.lo, 29));
    std::size_t i = 0;
    while (i + 8 <= bytes) {
        uint64_t v = rng.next_u64();
        std::memcpy(out.data() + i, &v, 8);
        i += 8;
    }
    if (i < bytes) {
        uint64_t v = rng.next_u64();
        std::memcpy(out.data() + i, &v, bytes - i);
    }
    return out;
}

}  // namespace stateflow
