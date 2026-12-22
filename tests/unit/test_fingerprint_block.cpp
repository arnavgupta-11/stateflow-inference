// SPDX-License-Identifier: Apache-2.0
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "stateflow/block.hpp"
#include "stateflow/config.hpp"
#include "stateflow/model_fingerprint.hpp"
#include "stateflow/request.hpp"

using namespace stateflow;

TEST(Fingerprint, DigestIsStable) {
    ModelFingerprint a, b;
    EXPECT_EQ(a.digest(), b.digest());
    EXPECT_TRUE(a.compatible_with(b));
}

TEST(Fingerprint, EveryCompatibilityFieldMatters) {
    ModelFingerprint base;
    auto differs = [&](auto mutate) {
        ModelFingerprint f = base;
        mutate(f);
        return f.digest() != base.digest();
    };
    EXPECT_TRUE(differs([](auto& f) { f.model_id = "other"; }));
    EXPECT_TRUE(differs([](auto& f) { f.revision = "v2"; }));
    EXPECT_TRUE(differs([](auto& f) { f.tokenizer_id = "tok2"; }));
    EXPECT_TRUE(differs([](auto& f) { f.chat_template = "chatml-v2"; }));
    EXPECT_TRUE(differs([](auto& f) { f.num_layers = 40; }));
    EXPECT_TRUE(differs([](auto& f) { f.num_kv_heads = 4; }));
    EXPECT_TRUE(differs([](auto& f) { f.head_dim = 64; }));
    EXPECT_TRUE(differs([](auto& f) { f.attention = "mha"; }));
    EXPECT_TRUE(differs([](auto& f) { f.position_encoding = "alibi"; }));
    EXPECT_TRUE(differs([](auto& f) { f.rope_theta = 500000.0; }));
    EXPECT_TRUE(differs([](auto& f) { f.kv_dtype = KVDType::FP8; }));
    EXPECT_TRUE(differs([](auto& f) { f.kv_layout = "paged_hnd"; }));
    EXPECT_TRUE(differs([](auto& f) { f.adapter_id = "lora-123"; }));
}

TEST(Fingerprint, KvBytesPerToken) {
    ModelFingerprint f;  // 32 layers, 8 kv heads, 128 dim, fp16
    EXPECT_EQ(f.kv_bytes_per_token(), 2ULL * 32 * 8 * 128 * 2);
    f.kv_dtype = KVDType::FP8;
    EXPECT_EQ(f.kv_bytes_per_token(), 2ULL * 32 * 8 * 128);
}

TEST(Fingerprint, ValidationAndJsonRoundTrip) {
    ModelFingerprint f;
    EXPECT_TRUE(f.validate().empty());
    f.num_layers = 0;
    f.num_attention_heads = 6;
    f.num_kv_heads = 4;
    EXPECT_GE(f.validate().size(), 2u);
    ModelFingerprint g;
    g.adapter_id = "lora-x";
    auto back = ModelFingerprint::from_json(g.to_json());
    EXPECT_EQ(back.digest(), g.digest());
    EXPECT_THROW(ModelFingerprint::from_json(json::parse(R"({"kv_dtype": "fp5"})")), std::runtime_error);
}

TEST(Block, ChainHashesOnlyFullBlocks) {
    std::vector<uint32_t> toks(10);
    for (uint32_t i = 0; i < 10; ++i) toks[i] = i;
    ChainOptions opt;
    opt.block_tokens = 4;
    auto chain = compute_chain(BlockHash{1, 1}, toks, opt);
    EXPECT_EQ(chain.size(), 2u);  // 10 tokens -> 2 full blocks of 4
}

TEST(Block, ChainIdentityDependsOnParent) {
    // Spec example: [A..H], block size 4. Block 1 depends on block 0.
    std::vector<uint32_t> p1 = {1, 2, 3, 4, 5, 6, 7, 8};
    std::vector<uint32_t> p2 = {9, 2, 3, 4, 5, 6, 7, 8};  // same second block, different first
    ChainOptions opt;
    opt.block_tokens = 4;
    auto c1 = compute_chain(BlockHash{1, 1}, p1, opt);
    auto c2 = compute_chain(BlockHash{1, 1}, p2, opt);
    ASSERT_EQ(c1.size(), 2u);
    EXPECT_NE(c1[0], c2[0]);
    EXPECT_NE(c1[1], c2[1]);  // identical tokens, different causal prefix
}

TEST(Block, SharedPrefixSharesHashes) {
    std::vector<uint32_t> a = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    std::vector<uint32_t> b = {1, 2, 3, 4, 5, 6, 7, 8, 99, 98, 97, 96};
    ChainOptions opt;
    opt.block_tokens = 4;
    auto ca = compute_chain(BlockHash{1, 1}, a, opt);
    auto cb = compute_chain(BlockHash{1, 1}, b, opt);
    EXPECT_EQ(ca[0], cb[0]);
    EXPECT_EQ(ca[1], cb[1]);
    EXPECT_NE(ca[2], cb[2]);
}

TEST(Block, ModelAndNamespaceParticipate) {
    std::vector<uint32_t> t = {1, 2, 3, 4};
    ChainOptions opt;
    opt.block_tokens = 4;
    auto base = compute_chain(BlockHash{1, 1}, t, opt);
    EXPECT_NE(base, compute_chain(BlockHash{1, 2}, t, opt));
    opt.namespace_id = "tenant:b";
    EXPECT_NE(base, compute_chain(BlockHash{1, 1}, t, opt));
}

TEST(Block, MultimodalContentIdsAffectIdentity) {
    std::vector<uint32_t> t(8, 7);  // image placeholder tokens are identical
    ChainOptions a, b;
    a.block_tokens = b.block_tokens = 4;
    a.content_refs = {{1, "img:sha256:aaa"}};
    b.content_refs = {{1, "img:sha256:bbb"}};
    auto ca = compute_chain(BlockHash{1, 1}, t, a);
    auto cb = compute_chain(BlockHash{1, 1}, t, b);
    EXPECT_NE(ca[0], cb[0]);
    EXPECT_NE(ca[1], cb[1]);  // propagates through the chain
    ChainOptions c = a;
    c.content_refs = {{5, "img:sha256:aaa"}};  // same image, later position
    auto cc = compute_chain(BlockHash{1, 1}, t, c);
    EXPECT_NE(cc[0], ca[0]);
}

TEST(Block, StreamingMatchesMaterialized) {
    Request r;
    r.prompt = {Segment{11, 300, {}}, Segment{0, 0, {5, 6, 7}}, Segment{12, 100, {}}};
    r.response = {Segment{13, 70, {}}};
    auto toks = r.tokens(true);
    ChainOptions opt;
    opt.block_tokens = 64;
    opt.namespace_id = r.cache_namespace();
    auto direct = compute_chain(BlockHash{9, 9}, toks, opt);
    auto streamed = request_chain(r, BlockHash{9, 9}, 64, true);
    EXPECT_EQ(direct, streamed);
    EXPECT_EQ(streamed.size(), (300u + 3 + 100 + 70) / 64);
    auto prompt_only = request_chain(r, BlockHash{9, 9}, 64, false);
    EXPECT_EQ(prompt_only.size(), 403u / 64);
    for (std::size_t i = 0; i < prompt_only.size(); ++i) EXPECT_EQ(prompt_only[i], streamed[i]);
}

TEST(Block, TenantNamespacesIsolateUnlessShared) {
    Request a, b;
    a.tenant = "alice";
    b.tenant = "bob";
    a.prompt = b.prompt = {Segment{77, 256, {}}};
    EXPECT_NE(request_chain(a, BlockHash{1, 1}, 64, false), request_chain(b, BlockHash{1, 1}, 64, false));
    a.share_scope = b.share_scope = "public";
    EXPECT_EQ(request_chain(a, BlockHash{1, 1}, 64, false), request_chain(b, BlockHash{1, 1}, 64, false));
}

TEST(Block, DescribeState) {
    EXPECT_EQ(describe_state(BlockLifecycle::Resident, TierId::HBM, TierId::HBM), "RESIDENT_T0");
    EXPECT_EQ(describe_state(BlockLifecycle::Demoting, TierId::HBM, TierId::Host), "DEMOTING_T0_T1");
    EXPECT_EQ(describe_state(BlockLifecycle::Promoting, TierId::Disk, TierId::HBM), "PROMOTING_T2_T0");
    EXPECT_EQ(describe_state(BlockLifecycle::ChecksumFailed, TierId::Disk, TierId::Disk), "CHECKSUM_FAILED");
}

TEST(Request, JsonRoundTrip) {
    Request r;
    r.id = RequestId(5);
    r.arrival_us = 1234;
    r.tenant = "t1";
    r.share_scope = "public";
    r.priority = Priority::Batch;
    r.session = 9;
    r.prompt = {Segment{1, 10, {}}, Segment{0, 0, {4, 5}}};
    r.response = {Segment{2, 8, {}}};
    r.output_tokens = 8;
    r.deadline_us = 500;
    r.content_refs = {{3, "img:x"}};
    auto back = Request::from_json(json::parse(r.to_json().dump()));
    EXPECT_EQ(back.to_json().dump(), r.to_json().dump());
    EXPECT_EQ(back.tokens(true), r.tokens(true));
}

TEST(Fingerprint, ZeroKvHeadsIsReportedNotACrash) {
    // Regression: validate() used to compute num_attention_heads % num_kv_heads
    // after reporting num_kv_heads == 0, which divided by zero.
    ModelFingerprint f;
    f.num_kv_heads = 0;
    std::vector<std::string> errs;
    EXPECT_NO_THROW(errs = f.validate());
    ASSERT_FALSE(errs.empty());
    EXPECT_NE(errs[0].find("num_kv_heads"), std::string::npos);
    EXPECT_FALSE(validate_config(json::parse(R"({"model": {"num_kv_heads": 0}, "workers": [{"id": "a"}],
        "memory_tiers": [{"id": "hbm", "type": "simulated", "capacity_bytes": 1000}]})"))
                     .empty());
}

TEST(Request, MalformedSegmentsAreRejectedNotWrapped) {
    // Regression: a negative length wrapped to ~4.3 billion tokens and a huge
    // one was accepted, so one bad trace line made replay run indefinitely.
    auto parse = [](const char* text) { return Request::from_json(json::parse(text)); };
    EXPECT_THROW(parse(R"({"id": 1, "prompt": [{"seed": 1, "len": -1}]})"), std::runtime_error);
    EXPECT_THROW(parse(R"({"id": 1, "prompt": [{"seed": 1, "len": 3000000000}]})"), std::runtime_error);
    EXPECT_THROW(parse(R"({"id": 1, "prompt": [{"tokens": [1, -2]}]})"), std::runtime_error);
    EXPECT_THROW(parse(R"({"id": 1, "prompt": [{"tokens": [5000000000]}]})"), std::runtime_error);
    EXPECT_THROW(parse(R"({"id": 1, "output_tokens": -5, "prompt": [{"seed": 1, "len": 4}]})"), std::runtime_error);
    EXPECT_NO_THROW(parse(R"({"id": 1, "prompt": [{"seed": 1, "len": 4}, {"tokens": [0, 4294967295]}]})"));
}
