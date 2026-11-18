// SPDX-License-Identifier: Apache-2.0
// Inference requests. Prompts are described as segments: a literal token list
// or a (seed, length) pair expanding to deterministic synthetic tokens. Shared
// segments produce *exactly* identical token sequences, so prefix reuse is
// based on true token identity rather than a character approximation.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "stateflow/block.hpp"
#include "stateflow/json.hpp"
#include "stateflow/types.hpp"

namespace stateflow {

struct Segment {
    uint64_t seed = 0;
    uint32_t length = 0;
    std::vector<uint32_t> literal;  ///< when non-empty, used instead of (seed, length)
    [[nodiscard]] uint64_t size() const { return literal.empty() ? length : literal.size(); }
    [[nodiscard]] uint32_t token(uint64_t i) const;
};

struct Request {
    RequestId id{0};
    SimTimeUs arrival_us = 0;
    std::string tenant = "default";
    /// Explicit cross-tenant sharing scope. Empty = tenant-private cache namespace.
    std::string share_scope;
    Priority priority = Priority::Interactive;
    uint64_t session = 0;
    std::vector<Segment> prompt;
    std::vector<Segment> response;  ///< generated tokens (cacheable for multi-turn reuse)
    uint32_t output_tokens = 0;
    SimTimeUs deadline_us = 0;      ///< relative latency target (0 = none)
    std::vector<ContentRef> content_refs;

    [[nodiscard]] uint64_t prompt_tokens() const;
    [[nodiscard]] uint64_t response_tokens() const;
    [[nodiscard]] std::string cache_namespace() const {
        return share_scope.empty() ? "tenant:" + tenant : "shared:" + share_scope;
    }
    /// Materialize prompt (+ optionally response) tokens.
    [[nodiscard]] std::vector<uint32_t> tokens(bool include_response = false) const;

    [[nodiscard]] json::Value to_json() const;
    static Request from_json(const json::Value& v);
};

/// Chained block hashes for a request's prompt (and optionally its response).
std::vector<BlockHash> request_chain(const Request& r, const BlockHash& model_digest, uint32_t block_tokens,
                                     bool include_response);

}  // namespace stateflow
