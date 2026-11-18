// SPDX-License-Identifier: Apache-2.0
// KV-cache block metadata, lifecycle states and chained prefix identity.
#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "stateflow/model_fingerprint.hpp"
#include "stateflow/types.hpp"

namespace stateflow {

/// Explicit block lifecycle (see docs/architecture.md, "Block lifecycle").
enum class BlockLifecycle : uint8_t {
    Created,         ///< metadata exists, payload not yet stored
    Resident,        ///< stored and available in `tier`
    Demoting,        ///< moving to a slower tier; source copy still valid
    Promoting,       ///< moving to a faster tier; source copy still valid
    TransferFailed,  ///< last move failed; source copy retained (transient)
    ChecksumFailed,  ///< payload failed validation; block unusable
    PendingDeletion, ///< deletion requested while busy; removed when idle
    Evicted,         ///< removed from every tier
    Recovering,      ///< being restored from another verified copy
};
const char* to_string(BlockLifecycle s);

/// Human-readable state such as "RESIDENT_T0" or "DEMOTING_T0_T1".
std::string describe_state(BlockLifecycle s, TierId tier, TierId target);

struct KVBlockMetadata {
    BlockHash hash;           ///< chained content hash == block id
    BlockHash parent;         ///< empty for the first block of a chain
    BlockHash model_digest;   ///< ModelFingerprint::digest()
    std::string tenant_id;    ///< namespace the block belongs to
    uint64_t session_id = 0;

    uint32_t depth = 0;       ///< index of the block within its chain
    uint64_t token_start = 0;
    uint32_t token_count = 0;
    uint64_t payload_bytes = 0;  ///< logical KV size (used for capacity)
    KVDType dtype = KVDType::FP16;
    std::string layout = "paged_nhd";

    WorkerId owner = kNoWorker;
    uint32_t checksum = 0;    ///< CRC-32C of the materialized payload

    SimTimeUs created_at = 0;
    SimTimeUs last_accessed_at = 0;
    uint64_t access_count = 0;

    [[nodiscard]] std::string block_id() const { return hash.hex(); }
};

/// A token-position-anchored non-text input (image, audio, ...). Its content
/// id participates in the identity of the block containing `position`, and
/// through hash chaining, every later block.
struct ContentRef {
    uint64_t position = 0;
    std::string content_id;
};

struct ChainOptions {
    uint32_t block_tokens = 64;
    /// Cache namespace: the tenant id, or an explicitly shared scope.
    std::string namespace_id = "default";
    std::vector<ContentRef> content_refs;  ///< sorted by position
};

/// Hash of one block given its parent (chained identity).
BlockHash hash_block(const BlockHash& model_digest, const std::string& namespace_id, const BlockHash& parent,
                     std::span<const uint32_t> tokens, std::span<const ContentRef> refs_in_block);

/// Compute the chained hashes of every *full* block of `tokens`.
std::vector<BlockHash> compute_chain(const BlockHash& model_digest, std::span<const uint32_t> tokens,
                                     const ChainOptions& opt);

/// Streaming variant: `next_token(i)` returns token i for i in [0, total).
std::vector<BlockHash> compute_chain_streaming(const BlockHash& model_digest, uint64_t total_tokens,
                                               const std::function<uint32_t(uint64_t)>& next_token,
                                               const ChainOptions& opt);

}  // namespace stateflow
