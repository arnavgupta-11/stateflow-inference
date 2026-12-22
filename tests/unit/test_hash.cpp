// SPDX-License-Identifier: Apache-2.0
#include <cstdint>
#include <cstddef>
#include <algorithm>
#include <gtest/gtest.h>

#include <set>
#include <span>
#include <string>

#include "stateflow/hash.hpp"

using namespace stateflow;

TEST(Hash, Hasher128IsDeterministic) {
    auto a = Hasher128(7).update_str("hello").update_u64(42).finish();
    auto b = Hasher128(7).update_str("hello").update_u64(42).finish();
    EXPECT_EQ(a, b);
    EXPECT_FALSE(a.empty());
}

TEST(Hash, SeedAndInputChangeOutput) {
    auto base = Hasher128(1).update_u64(1).finish();
    EXPECT_NE(base, Hasher128(2).update_u64(1).finish());
    EXPECT_NE(base, Hasher128(1).update_u64(2).finish());
}

TEST(Hash, StringsAreLengthPrefixed) {
    auto ab_c = Hasher128().update_str("ab").update_str("c").finish();
    auto a_bc = Hasher128().update_str("a").update_str("bc").finish();
    EXPECT_NE(ab_c, a_bc);
}

TEST(Hash, NoCollisionsAcrossManyInputs) {
    std::set<BlockHash> seen;
    for (uint64_t i = 0; i < 100000; ++i) seen.insert(Hasher128().update_u64(i).finish());
    EXPECT_EQ(seen.size(), 100000u);
}

TEST(Hash, HexRoundTrip) {
    BlockHash h{0x0123456789abcdefULL, 0xfedcba9876543210ULL};
    EXPECT_EQ(h.hex(), "0123456789abcdeffedcba9876543210");
    auto back = BlockHash::from_hex(h.hex());
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(*back, h);
    EXPECT_FALSE(BlockHash::from_hex("xyz").has_value());
    EXPECT_FALSE(BlockHash::from_hex(std::string(32, 'g')).has_value());
}

TEST(Hash, Crc32cKnownVector) {
    // Standard CRC-32C check value for "123456789".
    std::string s = "123456789";
    auto span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(s.data()), s.size());
    EXPECT_EQ(crc32c(span), 0xE3069283u);
}

TEST(Hash, Crc32cDetectsSingleBitFlip) {
    auto data = make_synthetic_payload(BlockHash{1, 2}, 4096);
    uint32_t c0 = crc32c(data);
    data[100] ^= std::byte{0x01};
    EXPECT_NE(c0, crc32c(data));
}

TEST(Rng, DeterministicAndInRange) {
    Rng a(123), b(123);
    for (int i = 0; i < 1000; ++i) {
        EXPECT_EQ(a.next_u64(), b.next_u64());
        double u = a.uniform();
        b.uniform();
        EXPECT_GE(u, 0.0);
        EXPECT_LT(u, 1.0);
        auto x = a.uniform_int(5, 9);
        b.uniform_int(5, 9);
        EXPECT_GE(x, 5);
        EXPECT_LE(x, 9);
    }
}

TEST(Rng, ExponentialMeanIsClose) {
    Rng r(9);
    double sum = 0;
    const int n = 200000;
    for (int i = 0; i < n; ++i) sum += r.exponential(10.0);
    EXPECT_NEAR(sum / n, 10.0, 0.2);
}

TEST(Zipf, SkewFavoursLowRanks) {
    ZipfSampler z(100, 1.2);
    Rng r(5);
    int first = 0, last = 0;
    for (int i = 0; i < 50000; ++i) {
        auto k = z.sample(r);
        EXPECT_LT(k, 100u);
        first += k == 0;
        last += k == 99;
    }
    EXPECT_GT(first, 10 * std::max(last, 1));
}

TEST(Zipf, ZeroExponentIsUniform) {
    ZipfSampler z(4, 0.0);
    Rng r(5);
    int counts[4] = {0, 0, 0, 0};
    for (int i = 0; i < 40000; ++i) ++counts[z.sample(r)];
    for (int c : counts) EXPECT_NEAR(c, 10000, 600);
}

TEST(Payload, SyntheticPayloadDeterministic) {
    EXPECT_EQ(make_synthetic_payload(BlockHash{3, 4}, 1000), make_synthetic_payload(BlockHash{3, 4}, 1000));
    EXPECT_NE(make_synthetic_payload(BlockHash{3, 4}, 1000), make_synthetic_payload(BlockHash{3, 5}, 1000));
    EXPECT_EQ(make_synthetic_payload(BlockHash{3, 4}, 13).size(), 13u);
}
