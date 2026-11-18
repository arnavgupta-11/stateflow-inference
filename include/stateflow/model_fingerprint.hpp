// SPDX-License-Identifier: Apache-2.0
// Model compatibility fingerprint: two KV blocks may only be reused across
// requests whose fingerprints are identical.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "stateflow/json.hpp"
#include "stateflow/types.hpp"

namespace stateflow {

enum class KVDType : uint8_t { FP32, FP16, BF16, FP8, INT8 };
const char* to_string(KVDType d);
std::optional<KVDType> kv_dtype_from_string(std::string_view s);
uint32_t dtype_size_bytes(KVDType d);

struct ModelFingerprint {
    std::string model_id = "synthetic-transformer";
    std::string revision = "v1";            ///< revision or weights hash
    std::string tokenizer_id = "synthetic-tokenizer-v1";
    std::string chat_template = "none";     ///< prompt-rendering version
    uint32_t num_layers = 32;
    uint32_t num_attention_heads = 32;
    uint32_t num_kv_heads = 8;              ///< GQA when < num_attention_heads
    uint32_t head_dim = 128;
    std::string attention = "gqa";          ///< attention configuration
    std::string position_encoding = "rope";
    double rope_theta = 10000.0;
    uint32_t max_context = 32768;
    KVDType kv_dtype = KVDType::FP16;
    std::string kv_layout = "paged_nhd";    ///< KV tensor layout
    std::string adapter_id;                 ///< LoRA/adapter identity ("" = base)

    /// 128-bit digest over every compatibility-relevant field.
    [[nodiscard]] BlockHash digest() const;
    [[nodiscard]] bool compatible_with(const ModelFingerprint& o) const { return digest() == o.digest(); }

    /// Bytes of K+V state per token across all layers.
    [[nodiscard]] uint64_t kv_bytes_per_token() const {
        return 2ULL * num_layers * num_kv_heads * head_dim * dtype_size_bytes(kv_dtype);
    }

    /// Returns human-readable validation errors (empty if valid).
    [[nodiscard]] std::vector<std::string> validate() const;

    static ModelFingerprint from_json(const json::Value& v);
    [[nodiscard]] json::Value to_json() const;
};

}  // namespace stateflow
