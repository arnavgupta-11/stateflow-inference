// SPDX-License-Identifier: Apache-2.0
#include "stateflow/block.hpp"

#include <algorithm>
#include <string>
#include <span>
#include <cstdint>
#include <vector>
#include <functional>
#include <cstddef>

#include "stateflow/hash.hpp"

namespace stateflow {

const char* to_string(BlockLifecycle s) {
    switch (s) {
        case BlockLifecycle::Created: return "CREATED";
        case BlockLifecycle::Resident: return "RESIDENT";
        case BlockLifecycle::Demoting: return "DEMOTING";
        case BlockLifecycle::Promoting: return "PROMOTING";
        case BlockLifecycle::TransferFailed: return "TRANSFER_FAILED";
        case BlockLifecycle::ChecksumFailed: return "CHECKSUM_FAILED";
        case BlockLifecycle::PendingDeletion: return "PENDING_DELETION";
        case BlockLifecycle::Evicted: return "EVICTED";
        case BlockLifecycle::Recovering: return "RECOVERING";
    }
    return "UNKNOWN";
}

std::string describe_state(BlockLifecycle s, TierId tier, TierId target) {
    auto t = [](TierId x) { return "T" + std::to_string(tier_index(x)); };
    switch (s) {
        case BlockLifecycle::Resident: return "RESIDENT_" + t(tier);
        case BlockLifecycle::Demoting: return "DEMOTING_" + t(tier) + "_" + t(target);
        case BlockLifecycle::Promoting: return "PROMOTING_" + t(tier) + "_" + t(target);
        default: return to_string(s);
    }
}

BlockHash hash_block(const BlockHash& model_digest, const std::string& namespace_id, const BlockHash& parent,
                     std::span<const uint32_t> tokens, std::span<const ContentRef> refs_in_block) {
    Hasher128 h(0x424C4F434B000001ULL);  // "BLOCK"
    h.update_hash(model_digest);
    h.update_str(namespace_id);
    h.update_hash(parent);
    h.update_u64(tokens.size());
    for (uint32_t t : tokens) h.update_u32(t);
    h.update_u64(refs_in_block.size());
    for (const auto& r : refs_in_block) {
        h.update_u64(r.position);
        h.update_str(r.content_id);
    }
    return h.finish();
}

std::vector<BlockHash> compute_chain(const BlockHash& model_digest, std::span<const uint32_t> tokens,
                                     const ChainOptions& opt) {
    return compute_chain_streaming(
        model_digest, tokens.size(), [&](uint64_t i) { return tokens[i]; }, opt);
}

std::vector<BlockHash> compute_chain_streaming(const BlockHash& model_digest, uint64_t total_tokens,
                                               const std::function<uint32_t(uint64_t)>& next_token,
                                               const ChainOptions& opt) {
    std::vector<BlockHash> out;
    if (opt.block_tokens == 0) return out;
    const uint64_t full_blocks = total_tokens / opt.block_tokens;
    out.reserve(full_blocks);
    std::vector<uint32_t> buf(opt.block_tokens);
    std::vector<ContentRef> refs;
    BlockHash parent{};
    std::size_t ref_idx = 0;
    for (uint64_t b = 0; b < full_blocks; ++b) {
        const uint64_t start = b * opt.block_tokens;
        for (uint32_t i = 0; i < opt.block_tokens; ++i) buf[i] = next_token(start + i);
        refs.clear();
        while (ref_idx < opt.content_refs.size() && opt.content_refs[ref_idx].position < start + opt.block_tokens) {
            if (opt.content_refs[ref_idx].position >= start) refs.push_back(opt.content_refs[ref_idx]);
            ++ref_idx;
        }
        BlockHash h = hash_block(model_digest, opt.namespace_id, parent, buf, refs);
        out.push_back(h);
        parent = h;
    }
    return out;
}

}  // namespace stateflow
