// SPDX-License-Identifier: Apache-2.0
#include "stateflow/model_fingerprint.hpp"

#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "stateflow/hash.hpp"

namespace stateflow {

const char* to_string(KVDType d) {
    switch (d) {
        case KVDType::FP32: return "fp32";
        case KVDType::FP16: return "fp16";
        case KVDType::BF16: return "bf16";
        case KVDType::FP8: return "fp8";
        case KVDType::INT8: return "int8";
    }
    return "unknown";
}

std::optional<KVDType> kv_dtype_from_string(std::string_view s) {
    if (s == "fp32" || s == "float32") return KVDType::FP32;
    if (s == "fp16" || s == "float16") return KVDType::FP16;
    if (s == "bf16" || s == "bfloat16") return KVDType::BF16;
    if (s == "fp8" || s == "fp8_e4m3") return KVDType::FP8;
    if (s == "int8") return KVDType::INT8;
    return std::nullopt;
}

uint32_t dtype_size_bytes(KVDType d) {
    switch (d) {
        case KVDType::FP32: return 4;
        case KVDType::FP16:
        case KVDType::BF16: return 2;
        case KVDType::FP8:
        case KVDType::INT8: return 1;
    }
    return 2;
}

BlockHash ModelFingerprint::digest() const {
    Hasher128 h(0x46494E4745525052ULL);  // "FINGERPR"
    h.update_str("stateflow.fingerprint.v1");
    h.update_str(model_id).update_str(revision).update_str(tokenizer_id).update_str(chat_template);
    h.update_u32(num_layers).update_u32(num_attention_heads).update_u32(num_kv_heads).update_u32(head_dim);
    h.update_str(attention).update_str(position_encoding);
    uint64_t theta_bits = 0;
    std::memcpy(&theta_bits, &rope_theta, sizeof theta_bits);
    h.update_u64(theta_bits).update_u32(max_context);
    h.update_str(to_string(kv_dtype)).update_str(kv_layout).update_str(adapter_id);
    return h.finish();
}

std::vector<std::string> ModelFingerprint::validate() const {
    std::vector<std::string> errs;
    if (model_id.empty()) errs.emplace_back("model.model_id must not be empty");
    if (revision.empty()) errs.emplace_back("model.revision must not be empty");
    if (tokenizer_id.empty()) errs.emplace_back("model.tokenizer_id must not be empty");
    if (num_layers == 0) errs.emplace_back("model.num_layers must be > 0");
    if (num_kv_heads == 0) errs.emplace_back("model.num_kv_heads must be > 0");
    if (head_dim == 0) errs.emplace_back("model.head_dim must be > 0");
    if (num_attention_heads < num_kv_heads) errs.emplace_back("model.num_attention_heads must be >= num_kv_heads");
    if (num_kv_heads != 0 && num_attention_heads % num_kv_heads != 0)
        errs.emplace_back("model.num_attention_heads must be a multiple of num_kv_heads");
    return errs;
}

ModelFingerprint ModelFingerprint::from_json(const json::Value& v) {
    ModelFingerprint f;
    f.model_id = v.get_string("model_id", f.model_id);
    f.revision = v.get_string("revision", f.revision);
    f.tokenizer_id = v.get_string("tokenizer_id", f.tokenizer_id);
    f.chat_template = v.get_string("chat_template", f.chat_template);
    f.num_layers = static_cast<uint32_t>(v.get_int("num_layers", f.num_layers));
    f.num_attention_heads = static_cast<uint32_t>(v.get_int("num_attention_heads", f.num_attention_heads));
    f.num_kv_heads = static_cast<uint32_t>(v.get_int("num_kv_heads", f.num_kv_heads));
    f.head_dim = static_cast<uint32_t>(v.get_int("head_dim", f.head_dim));
    f.attention = v.get_string("attention", f.attention);
    f.position_encoding = v.get_string("position_encoding", f.position_encoding);
    f.rope_theta = v.get_double("rope_theta", f.rope_theta);
    f.max_context = static_cast<uint32_t>(v.get_int("max_context", f.max_context));
    if (auto d = kv_dtype_from_string(v.get_string("kv_dtype", "fp16")))
        f.kv_dtype = *d;
    else
        throw std::runtime_error("model.kv_dtype: unknown dtype '" + v.get_string("kv_dtype") + "'");
    f.kv_layout = v.get_string("kv_layout", f.kv_layout);
    f.adapter_id = v.get_string("adapter_id", f.adapter_id);
    return f;
}

json::Value ModelFingerprint::to_json() const {
    json::Value v;
    v.set("model_id", model_id);
    v.set("revision", revision);
    v.set("tokenizer_id", tokenizer_id);
    v.set("chat_template", chat_template);
    v.set("num_layers", num_layers);
    v.set("num_attention_heads", num_attention_heads);
    v.set("num_kv_heads", num_kv_heads);
    v.set("head_dim", head_dim);
    v.set("attention", attention);
    v.set("position_encoding", position_encoding);
    v.set("rope_theta", rope_theta);
    v.set("max_context", max_context);
    v.set("kv_dtype", to_string(kv_dtype));
    v.set("kv_layout", kv_layout);
    v.set("adapter_id", adapter_id);
    v.set("digest", digest().hex());
    v.set("kv_bytes_per_token", kv_bytes_per_token());
    return v;
}

}  // namespace stateflow
