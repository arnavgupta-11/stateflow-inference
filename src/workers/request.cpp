// SPDX-License-Identifier: Apache-2.0
#include "stateflow/request.hpp"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "stateflow/hash.hpp"

namespace stateflow {

uint32_t Segment::token(uint64_t i) const {
    if (!literal.empty()) return literal[i];
    return synthetic_token(seed, i);
}

uint64_t Request::prompt_tokens() const {
    uint64_t n = 0;
    for (const auto& s : prompt) n += s.size();
    return n;
}

uint64_t Request::response_tokens() const {
    uint64_t n = 0;
    for (const auto& s : response) n += s.size();
    return n;
}

std::vector<uint32_t> Request::tokens(bool include_response) const {
    std::vector<uint32_t> out;
    out.reserve(prompt_tokens() + (include_response ? response_tokens() : 0));
    auto emit = [&](const std::vector<Segment>& segs) {
        for (const auto& s : segs)
            for (uint64_t i = 0; i < s.size(); ++i) out.push_back(s.token(i));
    };
    emit(prompt);
    if (include_response) emit(response);
    return out;
}

namespace {

// Traces are external input: range-check every number instead of letting a
// cast wrap it (a length of -1 used to become ~4.3 billion tokens).
constexpr int64_t kMaxSegmentTokens = 1 << 24;  // far above any model context

uint32_t checked_u32(const json::Value& v, const char* what, int64_t max) {
    const int64_t x = v.as_int();
    if (x < 0 || x > max)
        throw std::runtime_error(std::string(what) + " must be between 0 and " + std::to_string(max) + ", got " +
                                 std::to_string(x));
    return static_cast<uint32_t>(x);
}

uint32_t token_id(const json::Value& t) {
    return checked_u32(t, "token id", UINT32_MAX);
}

json::Value segments_to_json(const std::vector<Segment>& segs) {
    json::Value arr{json::Array{}};
    for (const auto& s : segs) {
        json::Value o;
        if (!s.literal.empty()) {
            json::Array toks;
            for (auto t : s.literal) toks.emplace_back(t);
            o.set("tokens", json::Value(std::move(toks)));
        } else {
            o.set("seed", s.seed);
            o.set("len", s.length);
        }
        arr.push_back(std::move(o));
    }
    return arr;
}

std::vector<Segment> segments_from_json(const json::Value* v) {
    std::vector<Segment> out;
    if (!v) return out;
    for (const auto& e : v->as_array()) {
        Segment s;
        if (const auto* toks = e.find("tokens")) {
            for (const auto& t : toks->as_array()) s.literal.push_back(token_id(t));
        } else {
            s.seed = static_cast<uint64_t>(e.get_int("seed"));
            if (const auto* len = e.find("len")) s.length = checked_u32(*len, "segment len", kMaxSegmentTokens);
        }
        out.push_back(std::move(s));
    }
    return out;
}
}  // namespace

json::Value Request::to_json() const {
    json::Value v;
    v.set("id", id.value);
    v.set("arrival_us", arrival_us);
    v.set("tenant", tenant);
    if (!share_scope.empty()) v.set("share_scope", share_scope);
    v.set("priority", to_string(priority));
    v.set("session", session);
    v.set("prompt", segments_to_json(prompt));
    if (!response.empty()) v.set("response", segments_to_json(response));
    v.set("output_tokens", output_tokens);
    if (deadline_us) v.set("deadline_us", deadline_us);
    if (!content_refs.empty()) {
        json::Value refs{json::Array{}};
        for (const auto& r : content_refs) {
            json::Value o;
            o.set("pos", r.position);
            o.set("id", r.content_id);
            refs.push_back(std::move(o));
        }
        v.set("content_refs", std::move(refs));
    }
    return v;
}

Request Request::from_json(const json::Value& v) {
    Request r;
    r.id = RequestId(static_cast<uint64_t>(v.get_int("id")));
    r.arrival_us = v.get_int("arrival_us");
    r.tenant = v.get_string("tenant", "default");
    r.share_scope = v.get_string("share_scope");
    auto p = priority_from_string(v.get_string("priority", "interactive"));
    if (!p) throw std::runtime_error("trace: unknown priority '" + v.get_string("priority") + "'");
    r.priority = *p;
    r.session = static_cast<uint64_t>(v.get_int("session"));
    if (const auto* lit = v.find("prompt_tokens"); lit && lit->is_array()) {
        Segment s;
        for (const auto& t : lit->as_array()) s.literal.push_back(token_id(t));
        r.prompt.push_back(std::move(s));
    } else {
        r.prompt = segments_from_json(v.find("prompt"));
    }
    r.response = segments_from_json(v.find("response"));
    if (const auto* out = v.find("output_tokens"))
        r.output_tokens = checked_u32(*out, "output_tokens", kMaxSegmentTokens);
    else
        r.output_tokens = static_cast<uint32_t>(r.response_tokens());
    r.deadline_us = v.get_int("deadline_us");
    if (const auto* refs = v.find("content_refs")) {
        for (const auto& e : refs->as_array())
            r.content_refs.push_back(ContentRef{static_cast<uint64_t>(e.get_int("pos")), e.get_string("id")});
    }
    return r;
}

std::vector<BlockHash> request_chain(const Request& r, const BlockHash& model_digest, uint32_t block_tokens,
                                     bool include_response) {
    ChainOptions opt;
    opt.block_tokens = block_tokens;
    opt.namespace_id = r.cache_namespace();
    opt.content_refs = r.content_refs;
    const uint64_t total = r.prompt_tokens() + (include_response ? r.response_tokens() : 0);
    // Sequential cursor over prompt then response segments.
    std::size_t seg = 0;
    uint64_t off = 0;
    bool in_response = false;
    auto next = [&](uint64_t) -> uint32_t {
        while (true) {
            const auto& segs = in_response ? r.response : r.prompt;
            if (seg < segs.size() && off < segs[seg].size()) return segs[seg].token(off++);
            if (seg < segs.size()) {
                ++seg;
                off = 0;
                continue;
            }
            if (!in_response) {
                in_response = true;
                seg = 0;
                off = 0;
                continue;
            }
            throw std::logic_error("request_chain: token cursor overrun");
        }
    };
    return compute_chain_streaming(model_digest, total, next, opt);
}

}  // namespace stateflow
