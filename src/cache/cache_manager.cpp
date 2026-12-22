// SPDX-License-Identifier: Apache-2.0
#include "stateflow/cache_manager.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <cstddef>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>
#include <utility>
#include <string>

namespace stateflow {

namespace {
using Clock = std::chrono::steady_clock;
uint64_t ns_since(Clock::time_point t) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count());
}
}  // namespace

const char* to_string(CacheStatus s) {
    switch (s) {
        case CacheStatus::Ok: return "ok";
        case CacheStatus::AlreadyPresent: return "already_present";
        case CacheStatus::NotFound: return "not_found";
        case CacheStatus::Busy: return "busy";
        case CacheStatus::NoCapacity: return "no_capacity";
        case CacheStatus::SourceReadFailed: return "source_read_failed";
        case CacheStatus::DestWriteFailed: return "dest_write_failed";
        case CacheStatus::ChecksumMismatch: return "checksum_mismatch";
        case CacheStatus::SourceCorrupt: return "source_corrupt";
        case CacheStatus::InvalidTier: return "invalid_tier";
    }
    return "unknown";
}

CacheManager::CacheManager(CacheManagerConfig cfg, std::vector<std::unique_ptr<StorageTier>> tiers, EventSink* sink)
    : cfg_(std::move(cfg)), sink_(sink) {
    if (tiers.empty()) throw std::invalid_argument("CacheManager requires at least one tier");
    for (auto& t : tiers) {
        auto idx = tier_index(t->id());
        if (tiers_[idx]) throw std::invalid_argument(std::string("duplicate tier: ") + to_string(t->id()));
        policies_[idx] = make_eviction_policy(cfg_.eviction, cfg_.eviction_params);
        tiers_[idx] = std::move(t);
    }
    {
        std::lock_guard lk(mu_);
        emit_locked(EventType::WorkerRegistered, nullptr, fastest_tier(), fastest_tier(), 0);
    }
    flush_events();
}

CacheManager::~CacheManager() = default;

TierId CacheManager::fastest_tier() const {
    for (std::size_t i = 0; i < kNumTiers; ++i)
        if (tiers_[i]) return static_cast<TierId>(i);
    return TierId::HBM;
}

std::optional<TierId> CacheManager::next_slower(TierId t) const {
    for (std::size_t i = tier_index(t) + 1; i < kNumTiers; ++i)
        if (tiers_[i]) return static_cast<TierId>(i);
    return std::nullopt;
}

double CacheManager::modeled_move_us(TierId a, TierId b, uint64_t bytes) const {
    const auto* ta = tiers_[tier_index(a)].get();
    const auto* tb = tiers_[tier_index(b)].get();
    if (!ta || !tb) return 0;
    double bw = std::min(ta->cost_model().bandwidth_bytes_per_s, tb->cost_model().bandwidth_bytes_per_s);
    return ta->cost_model().latency_us + tb->cost_model().latency_us +
           (bw > 0 ? static_cast<double>(bytes) * 1e6 / bw : 0.0);
}

uint64_t CacheManager::free_locked(TierId t) const {
    const auto* tier = tiers_[tier_index(t)].get();
    uint64_t used = tier->used_bytes() + reserved_[tier_index(t)];
    return used >= tier->capacity_bytes() ? 0 : tier->capacity_bytes() - used;
}

VictimInfo CacheManager::victim_info_locked(const BlockHash& h) const {
    VictimInfo v;
    auto it = entries_.find(h);
    if (it == entries_.end()) return v;
    const auto& m = it->second.meta;
    v.payload_bytes = m.payload_bytes;
    v.token_count = m.token_count;
    v.depth = m.depth;
    v.access_count = m.access_count;
    v.created_at = m.created_at;
    v.last_accessed_at = m.last_accessed_at;
    if (auto c = children_.find(h); c != children_.end()) v.resident_children = c->second;
    // Marginal cost of regenerating this block alone given its cached ancestors.
    const double n = static_cast<double>(m.token_count);
    v.recompute_cost_us = n * cfg_.recompute_us_per_token +
                          cfg_.recompute_attn_us_per_token2 * n * (static_cast<double>(m.token_start) + n / 2.0);
    return v;
}

void CacheManager::emit_locked(EventType type, const Entry* e, TierId tier, TierId source, SimTimeUs now) {
    if (!sink_) return;
    CacheEvent ev;
    ev.type = type;
    ev.worker = cfg_.worker;
    if (e) {
        ev.hash = e->meta.hash;
        ev.parent = e->meta.parent;
        ev.model_digest = e->meta.model_digest;
        ev.token_count = e->meta.token_count;
    }
    ev.tier = tier;
    ev.source_tier = source;
    ev.sequence = ++sequence_;
    ev.generation = generation_;
    ev.timestamp = now;
    pending_events_.push_back(ev);
}

void CacheManager::flush_events() {
    if (!sink_) return;
    std::lock_guard pub(publish_mu_);
    std::vector<CacheEvent> evs;
    {
        std::lock_guard lk(mu_);
        evs.swap(pending_events_);
    }
    for (const auto& e : evs) sink_->publish(e);
}

void CacheManager::erase_locked(const BlockHash& h, bool count_eviction) {
    auto it = entries_.find(h);
    if (it == entries_.end()) return;
    Entry& e = it->second;
    if (auto* t = tiers_[tier_index(e.tier)].get()) t->remove(h);
    policies_[tier_index(e.tier)]->on_remove(h);
    if (!e.meta.parent.empty()) {
        if (auto c = children_.find(e.meta.parent); c != children_.end() && --c->second == 0) children_.erase(c);
    }
    emit_locked(EventType::BlockRemoved, &e, e.tier, e.tier, e.meta.last_accessed_at);
    if (count_eviction) ++counters_.evictions;
    entries_.erase(it);
}

bool CacheManager::make_room_locked(TierId t, uint64_t bytes, SimTimeUs now, OpReport& rep) {
    auto* tier = tiers_[tier_index(t)].get();
    if (!tier) return false;
    if (bytes > tier->capacity_bytes()) return false;
    auto& policy = *policies_[tier_index(t)];
    auto eligible = [&](const BlockHash& h) {
        auto it = entries_.find(h);
        return it != entries_.end() && it->second.tier == t && it->second.state == BlockLifecycle::Resident &&
               it->second.pins == 0 && !it->second.pending_delete;
    };
    auto info = [&](const BlockHash& h) { return victim_info_locked(h); };
    while (free_locked(t) < bytes) {
        auto victim = policy.choose_victim(eligible, info, now);
        if (!victim) return false;
        auto lower = next_slower(t);
        if (lower && cfg_.allow_offload) {
            OpReport sub;
            CacheStatus s = move_locked(*victim, *lower, now, sub);
            rep.modeled_us += sub.modeled_us;
            rep.measured_ns += sub.measured_ns;
            rep.demotions += sub.demotions;
            rep.evictions += sub.evictions;
            rep.logical_bytes_moved += sub.logical_bytes_moved;
            if (s == CacheStatus::Ok) {
                ++rep.demotions;
                continue;
            }
            // Could not offload (lower tier full of pinned blocks, I/O error,
            // or the block turned out corrupt): fall through to eviction.
            if (entries_.count(*victim) == 0) continue;  // already discarded (corrupt)
        }
        erase_locked(*victim, true);
        ++rep.evictions;
    }
    return true;
}

CacheStatus CacheManager::move_locked(const BlockHash& h, TierId to, SimTimeUs now, OpReport& rep) {
    auto it = entries_.find(h);
    if (it == entries_.end()) return CacheStatus::NotFound;
    if (!tiers_[tier_index(to)]) return CacheStatus::InvalidTier;
    Entry& e = it->second;
    if (e.tier == to) return CacheStatus::Ok;
    if (e.state != BlockLifecycle::Resident) return CacheStatus::Busy;
    const bool demote = tier_index(to) > tier_index(e.tier);
    if (demote && e.pins > 0) return CacheStatus::Busy;
    const TierId from = e.tier;
    const uint64_t bytes = e.meta.payload_bytes;

    // Step 1-2: mark transferring (blocks eviction / concurrent moves).
    e.state = demote ? BlockLifecycle::Demoting : BlockLifecycle::Promoting;
    e.target = to;
    if (!make_room_locked(to, bytes, now, rep)) {
        auto again = entries_.find(h);
        if (again != entries_.end()) again->second.state = BlockLifecycle::Resident;
        return CacheStatus::NoCapacity;
    }
    auto again = entries_.find(h);
    if (again == entries_.end()) return CacheStatus::NotFound;
    Entry& en = again->second;
    emit_locked(EventType::BlockTransferStarted, &en, to, from, now);

    auto t0 = Clock::now();
    // Step 3: read source.
    auto data = tiers_[tier_index(from)]->get(h);
    if (!data) {
        en.state = BlockLifecycle::Resident;
        ++counters_.transfer_failures;
        emit_locked(EventType::BlockTransferFailed, &en, from, from, now);
        rep.measured_ns += ns_since(t0);
        return CacheStatus::SourceReadFailed;
    }
    if (cfg_.verify_checksums && crc32c(*data) != en.meta.checksum) {
        ++counters_.checksum_failures;
        en.state = BlockLifecycle::ChecksumFailed;
        emit_locked(EventType::BlockTransferFailed, &en, from, from, now);
        erase_locked(h, false);
        rep.measured_ns += ns_since(t0);
        return CacheStatus::SourceCorrupt;
    }
    // Step 4: write destination.
    auto* dst = tiers_[tier_index(to)].get();
    if (!dst->put(h, *data, bytes)) {
        en.state = BlockLifecycle::Resident;
        ++counters_.transfer_failures;
        emit_locked(EventType::BlockTransferFailed, &en, from, from, now);
        rep.measured_ns += ns_since(t0);
        return CacheStatus::DestWriteFailed;
    }
    // Step 5: validate destination.
    if (cfg_.verify_checksums) {
        auto check = dst->get(h);
        if (!check || crc32c(*check) != en.meta.checksum) {
            dst->remove(h);
            en.state = BlockLifecycle::Resident;
            ++counters_.transfer_failures;
            ++counters_.checksum_failures;
            emit_locked(EventType::BlockTransferFailed, &en, from, from, now);
            rep.measured_ns += ns_since(t0);
            return CacheStatus::ChecksumMismatch;
        }
    }
    // Steps 6-8: commit, update index (via events), release the source copy.
    tiers_[tier_index(from)]->remove(h);
    policies_[tier_index(from)]->on_remove(h);
    policies_[tier_index(to)]->on_insert(h, now);
    en.tier = to;
    en.target = to;
    en.state = BlockLifecycle::Resident;
    const uint64_t io_ns = ns_since(t0);
    const double modeled = modeled_move_us(from, to, bytes);
    rep.measured_ns += io_ns;
    rep.modeled_us += modeled;
    rep.logical_bytes_moved += bytes;
    counters_.measured_transfer_ns += io_ns;
    counters_.modeled_transfer_us += modeled;
    if (demote) {
        ++counters_.demotions;
        counters_.bytes_demoted += bytes;
    } else {
        ++counters_.promotions;
        counters_.bytes_promoted += bytes;
    }
    emit_locked(EventType::BlockTransferCompleted, &en, to, from, now);
    emit_locked(demote ? EventType::BlockDemoted : EventType::BlockPromoted, &en, to, from, now);
    rep.tier = to;
    return CacheStatus::Ok;
}

OpReport CacheManager::insert(KVBlockMetadata meta, std::span<const std::byte> payload, SimTimeUs now,
                              TierId preferred) {
    OpReport rep;
    meta.checksum = crc32c(payload);
    meta.owner = cfg_.worker;
    meta.created_at = now;
    meta.last_accessed_at = now;
    {
        std::lock_guard lk(mu_);
        if (auto it = entries_.find(meta.hash); it != entries_.end()) {
            ++counters_.duplicate_inserts;
            Entry& e = it->second;
            e.meta.last_accessed_at = now;
            rep.status = CacheStatus::AlreadyPresent;
            rep.tier = e.tier;
            if (!tiers_[tier_index(preferred)]) preferred = fastest_tier();
            // The block was just recomputed, so a fresh copy exists in the fast
            // tier: keep it there and drop the stale slower copy (no read needed).
            if (tier_index(preferred) < tier_index(e.tier) && e.state == BlockLifecycle::Resident && e.pins == 0 &&
                !e.pending_delete && crc32c(payload) == e.meta.checksum) {
                const TierId from = e.tier;
                e.state = BlockLifecycle::Promoting;  // not a victim while we make room
                e.target = preferred;
                bool ok = make_room_locked(preferred, meta.payload_bytes, now, rep);
                auto again = entries_.find(meta.hash);
                if (again != entries_.end()) {
                    Entry& en = again->second;
                    auto* dst = tiers_[tier_index(preferred)].get();
                    auto t0 = Clock::now();
                    ok = ok && dst->put(meta.hash, payload, en.meta.payload_bytes);
                    rep.measured_ns += ns_since(t0);
                    en.state = BlockLifecycle::Resident;
                    if (ok) {
                        tiers_[tier_index(from)]->remove(meta.hash);
                        policies_[tier_index(from)]->on_remove(meta.hash);
                        policies_[tier_index(preferred)]->on_insert(meta.hash, now);
                        en.tier = preferred;
                        en.target = preferred;
                        ++counters_.refreshes;
                        emit_locked(EventType::BlockPromoted, &en, preferred, from, now);
                        rep.tier = preferred;
                    } else {
                        en.target = en.tier;
                        policies_[tier_index(en.tier)]->on_access(meta.hash, now);
                    }
                }
            } else {
                policies_[tier_index(e.tier)]->on_access(meta.hash, now);
            }
        } else {
            if (!tiers_[tier_index(preferred)]) preferred = fastest_tier();
            std::optional<TierId> target = preferred;
            bool stored = false;
            while (target) {
                if (make_room_locked(*target, meta.payload_bytes, now, rep)) {
                    auto* tier = tiers_[tier_index(*target)].get();
                    auto t0 = Clock::now();
                    bool ok = tier->put(meta.hash, payload, meta.payload_bytes);
                    if (ok && cfg_.verify_checksums) {
                        auto check = tier->get(meta.hash);
                        if (!check || crc32c(*check) != meta.checksum) {
                            tier->remove(meta.hash);
                            ++counters_.checksum_failures;
                            ok = false;
                        }
                    }
                    rep.measured_ns += ns_since(t0);
                    if (ok) {
                        Entry e;
                        e.meta = meta;
                        e.tier = *target;
                        e.target = *target;
                        e.state = BlockLifecycle::Created;
                        emit_locked(EventType::BlockCreated, &e, *target, *target, now);
                        e.state = BlockLifecycle::Resident;
                        auto [ins, _] = entries_.emplace(meta.hash, std::move(e));
                        policies_[tier_index(*target)]->on_insert(meta.hash, now);
                        if (!meta.parent.empty()) ++children_[meta.parent];
                        emit_locked(EventType::BlockStored, &ins->second, *target, *target, now);
                        ++counters_.inserts;
                        rep.status = CacheStatus::Ok;
                        rep.tier = *target;
                        stored = true;
                        break;
                    }
                    rep.status = CacheStatus::DestWriteFailed;
                }
                target = cfg_.allow_offload ? next_slower(*target) : std::nullopt;
            }
            if (!stored) {
                ++counters_.insert_failures;
                if (rep.status == CacheStatus::Ok) rep.status = CacheStatus::NoCapacity;
            }
        }
    }
    flush_events();
    return rep;
}

BlockView CacheManager::view_of(const Entry& e) const {
    BlockView v;
    v.meta = e.meta;
    v.tier = e.tier;
    v.target = e.target;
    v.state = e.state;
    v.pins = e.pins;
    v.pending_delete = e.pending_delete;
    return v;
}

std::optional<BlockView> CacheManager::lookup(const BlockHash& h) const {
    std::lock_guard lk(mu_);
    auto it = entries_.find(h);
    if (it == entries_.end()) return std::nullopt;
    return view_of(it->second);
}

bool CacheManager::contains_available(const BlockHash& h) const {
    auto v = lookup(h);
    return v && v->available();
}

std::size_t CacheManager::peek_longest_prefix(std::span<const BlockHash> chain, const BlockHash& model_digest) const {
    std::lock_guard lk(mu_);
    std::size_t n = 0;
    for (const auto& h : chain) {
        auto it = entries_.find(h);
        if (it == entries_.end() || !view_of(it->second).available() || it->second.meta.model_digest != model_digest)
            break;
        ++n;
    }
    return n;
}

std::size_t CacheManager::longest_prefix(std::span<const BlockHash> chain, const BlockHash& model_digest) {
    std::lock_guard lk(mu_);
    ++counters_.lookups;
    std::size_t n = 0;
    for (const auto& h : chain) {
        auto it = entries_.find(h);
        if (it == entries_.end() || !view_of(it->second).available() || it->second.meta.model_digest != model_digest)
            break;
        ++n;
    }
    counters_.hits += n;
    return n;
}

void CacheManager::touch(const BlockHash& h, SimTimeUs now) {
    std::lock_guard lk(mu_);
    auto it = entries_.find(h);
    if (it == entries_.end()) return;
    it->second.meta.last_accessed_at = now;
    ++it->second.meta.access_count;
    policies_[tier_index(it->second.tier)]->on_access(h, now);
}

bool CacheManager::pin(const BlockHash& h) {
    std::lock_guard lk(mu_);
    auto it = entries_.find(h);
    if (it == entries_.end() || !view_of(it->second).available()) return false;
    ++it->second.pins;
    return true;
}

void CacheManager::unpin(const BlockHash& h) {
    {
        std::lock_guard lk(mu_);
        auto it = entries_.find(h);
        if (it == entries_.end() || it->second.pins == 0) return;
        --it->second.pins;
        if (it->second.pins == 0 && it->second.pending_delete && it->second.state == BlockLifecycle::Resident) {
            erase_locked(h, false);
            ++counters_.removals;
        }
    }
    flush_events();
}

OpReport CacheManager::move(const BlockHash& h, TierId to, SimTimeUs now) {
    OpReport rep;
    TierId from{};
    uint64_t bytes = 0;
    uint32_t checksum = 0;
    uint64_t gen = 0;
    // Phase 1 (locked): validate, mark transferring, make and reserve room.
    {
        std::lock_guard lk(mu_);
        auto it = entries_.find(h);
        if (it == entries_.end()) {
            rep.status = CacheStatus::NotFound;
            return rep;
        }
        if (!tiers_[tier_index(to)]) {
            rep.status = CacheStatus::InvalidTier;
            return rep;
        }
        Entry& e = it->second;
        rep.tier = e.tier;
        if (e.tier == to) {
            rep.status = CacheStatus::Ok;
            return rep;
        }
        const bool demote = tier_index(to) > tier_index(e.tier);
        if (e.state != BlockLifecycle::Resident || e.pending_delete || (demote && e.pins > 0)) {
            rep.status = CacheStatus::Busy;
            return rep;
        }
        from = e.tier;
        bytes = e.meta.payload_bytes;
        checksum = e.meta.checksum;
        e.state = demote ? BlockLifecycle::Demoting : BlockLifecycle::Promoting;
        e.target = to;
        if (!make_room_locked(to, bytes, now, rep)) {
            if (auto again = entries_.find(h); again != entries_.end()) again->second.state = BlockLifecycle::Resident;
            rep.status = CacheStatus::NoCapacity;
        } else {
            reserved_[tier_index(to)] += bytes;
            emit_locked(EventType::BlockTransferStarted, &entries_.at(h), to, from, now);
        }
        gen = generation_;
    }
    flush_events();
    if (rep.status == CacheStatus::NoCapacity) return rep;

    // Phase 2 (unlocked): tier I/O.
    auto t0 = Clock::now();
    CacheStatus io_status = CacheStatus::Ok;
    auto* src = tiers_[tier_index(from)].get();
    auto* dst = tiers_[tier_index(to)].get();
    auto data = src->get(h);
    if (!data) {
        io_status = CacheStatus::SourceReadFailed;
    } else if (cfg_.verify_checksums && crc32c(*data) != checksum) {
        io_status = CacheStatus::SourceCorrupt;
    } else if (!dst->put(h, *data, bytes)) {
        io_status = CacheStatus::DestWriteFailed;
    } else if (cfg_.verify_checksums) {
        auto check = dst->get(h);
        if (!check || crc32c(*check) != checksum) {
            dst->remove(h);
            io_status = CacheStatus::ChecksumMismatch;
        }
    }
    const uint64_t io_ns = ns_since(t0);
    rep.measured_ns += io_ns;

    // Phase 3 (locked): commit or roll back.
    {
        std::lock_guard lk(mu_);
        auto it = entries_.find(h);
        if (gen != generation_ || it == entries_.end()) {
            // Cache was reset or block vanished during the transfer.
            if (io_status == CacheStatus::Ok) dst->remove(h);
            if (gen == generation_) reserved_[tier_index(to)] -= bytes;
            rep.status = CacheStatus::NotFound;
        } else {
            reserved_[tier_index(to)] -= bytes;
            Entry& e = it->second;
            const bool demote = tier_index(to) > tier_index(from);
            if (io_status == CacheStatus::Ok) {
                src->remove(h);
                policies_[tier_index(from)]->on_remove(h);
                policies_[tier_index(to)]->on_insert(h, now);
                e.tier = to;
                e.target = to;
                e.state = BlockLifecycle::Resident;
                const double modeled = modeled_move_us(from, to, bytes);
                rep.modeled_us += modeled;
                rep.logical_bytes_moved += bytes;
                counters_.modeled_transfer_us += modeled;
                counters_.measured_transfer_ns += io_ns;
                if (demote) {
                    ++counters_.demotions;
                    counters_.bytes_demoted += bytes;
                } else {
                    ++counters_.promotions;
                    counters_.bytes_promoted += bytes;
                }
                emit_locked(EventType::BlockTransferCompleted, &e, to, from, now);
                emit_locked(demote ? EventType::BlockDemoted : EventType::BlockPromoted, &e, to, from, now);
                rep.tier = to;
                if (e.pending_delete && e.pins == 0) {
                    erase_locked(h, false);
                    ++counters_.removals;
                }
            } else if (io_status == CacheStatus::SourceCorrupt) {
                ++counters_.checksum_failures;
                e.state = BlockLifecycle::ChecksumFailed;
                emit_locked(EventType::BlockTransferFailed, &e, from, from, now);
                erase_locked(h, false);
            } else {
                // Source copy is still valid: keep serving from it.
                ++counters_.transfer_failures;
                if (io_status == CacheStatus::ChecksumMismatch) ++counters_.checksum_failures;
                e.state = BlockLifecycle::Resident;
                e.target = from;
                emit_locked(EventType::BlockTransferFailed, &e, from, from, now);
                if (e.pending_delete && e.pins == 0) {
                    erase_locked(h, false);
                    ++counters_.removals;
                }
            }
            if (rep.status == CacheStatus::Ok) rep.status = io_status;
        }
    }
    flush_events();
    return rep;
}

std::optional<std::vector<std::byte>> CacheManager::read_payload(const BlockHash& h, OpReport* report) {
    TierId tier{};
    uint32_t checksum = 0;
    {
        std::lock_guard lk(mu_);
        auto it = entries_.find(h);
        if (it == entries_.end() || !view_of(it->second).available()) {
            if (report) report->status = CacheStatus::NotFound;
            return std::nullopt;
        }
        tier = it->second.tier;
        checksum = it->second.meta.checksum;
    }
    auto t0 = Clock::now();
    auto data = tiers_[tier_index(tier)]->get(h);
    if (report) {
        report->measured_ns += ns_since(t0);
        report->tier = tier;
    }
    if (!data) {
        if (report) report->status = CacheStatus::SourceReadFailed;
        std::lock_guard lk(mu_);
        ++counters_.transfer_failures;
        return std::nullopt;
    }
    if (cfg_.verify_checksums && crc32c(*data) != checksum) {
        {
            std::lock_guard lk(mu_);
            ++counters_.checksum_failures;
            auto it = entries_.find(h);
            if (it != entries_.end() && it->second.state == BlockLifecycle::Resident && it->second.pins == 0) {
                it->second.state = BlockLifecycle::ChecksumFailed;
                erase_locked(h, false);
            } else if (it != entries_.end()) {
                it->second.pending_delete = true;
            }
        }
        flush_events();
        if (report) report->status = CacheStatus::SourceCorrupt;
        return std::nullopt;
    }
    if (report) report->status = CacheStatus::Ok;
    return data;
}

CacheStatus CacheManager::remove(const BlockHash& h) {
    CacheStatus s = CacheStatus::Ok;
    {
        std::lock_guard lk(mu_);
        auto it = entries_.find(h);
        if (it == entries_.end()) return CacheStatus::NotFound;
        if (it->second.pins > 0 || it->second.state != BlockLifecycle::Resident) {
            it->second.pending_delete = true;
            s = CacheStatus::Busy;
        } else {
            erase_locked(h, false);
            ++counters_.removals;
        }
    }
    flush_events();
    return s;
}

std::size_t CacheManager::remove_tenant(const std::string& tenant_id) {
    std::vector<BlockHash> victims;
    {
        std::lock_guard lk(mu_);
        for (const auto& [h, e] : entries_)
            if (e.meta.tenant_id == tenant_id) victims.push_back(h);
    }
    for (const auto& h : victims) remove(h);
    return victims.size();
}

std::size_t CacheManager::expire(SimTimeUs now, SimTimeUs ttl_us) {
    std::size_t n = 0;
    {
        std::lock_guard lk(mu_);
        std::vector<BlockHash> victims;
        for (const auto& [h, e] : entries_)
            if (e.state == BlockLifecycle::Resident && e.pins == 0 && now - e.meta.last_accessed_at > ttl_us)
                victims.push_back(h);
        std::sort(victims.begin(), victims.end());
        for (const auto& h : victims) erase_locked(h, false);
        n = victims.size();
        counters_.expirations += n;
    }
    flush_events();
    return n;
}

void CacheManager::reset(SimTimeUs now) {
    {
        std::lock_guard lk(mu_);
        for (auto& t : tiers_)
            if (t) t->clear();
        for (std::size_t i = 0; i < kNumTiers; ++i) {
            if (policies_[i]) policies_[i] = make_eviction_policy(cfg_.eviction, cfg_.eviction_params);
            reserved_[i] = 0;
        }
        entries_.clear();
        children_.clear();
        ++generation_;
        emit_locked(EventType::CacheReset, nullptr, fastest_tier(), fastest_tier(), now);
    }
    flush_events();
}

CacheSnapshot CacheManager::snapshot() const {
    std::lock_guard lk(mu_);
    CacheSnapshot s;
    s.worker = cfg_.worker;
    s.sequence = sequence_;
    s.generation = generation_;
    s.blocks.reserve(entries_.size());
    for (const auto& [h, e] : entries_) {
        SnapshotEntry se;
        se.hash = h;
        se.parent = e.meta.parent;
        se.model_digest = e.meta.model_digest;
        se.tier = e.tier;
        se.token_count = e.meta.token_count;
        se.available = view_of(e).available();
        s.blocks.push_back(se);
    }
    std::sort(s.blocks.begin(), s.blocks.end(), [](const auto& a, const auto& b) { return a.hash < b.hash; });
    return s;
}

CacheCounters CacheManager::counters() const {
    std::lock_guard lk(mu_);
    return counters_;
}

std::size_t CacheManager::block_count() const {
    std::lock_guard lk(mu_);
    return entries_.size();
}

std::vector<TierUsage> CacheManager::tier_usage() const {
    std::vector<TierUsage> out;
    for (const auto& t : tiers_) {
        if (!t) continue;
        TierUsage u;
        u.tier = t->id();
        u.kind = t->kind();
        u.modeled = t->is_modeled();
        u.capacity_bytes = t->capacity_bytes();
        u.used_bytes = t->used_bytes();
        u.blocks = t->block_count();
        u.io = t->stats();
        out.push_back(u);
    }
    return out;
}

std::vector<std::string> CacheManager::check_invariants() const {
    std::lock_guard lk(mu_);
    std::vector<std::string> v;
    std::array<uint64_t, kNumTiers> expect{};
    for (const auto& [h, e] : entries_) {
        auto* t = tiers_[tier_index(e.tier)].get();
        if (!t) {
            v.push_back("block " + h.short_hex() + " in missing tier");
            continue;
        }
        if (!t->contains(h)) v.push_back("block " + h.short_hex() + " missing from tier " + to_string(e.tier));
        expect[tier_index(e.tier)] += e.meta.payload_bytes;
        if (e.state == BlockLifecycle::Resident && e.target != e.tier)
            v.push_back("resident block " + h.short_hex() + " has stale target");
    }
    for (std::size_t i = 0; i < kNumTiers; ++i) {
        if (!tiers_[i]) continue;
        // Transfers in flight may hold a destination copy; only check at rest.
        if (reserved_[i] == 0 && tiers_[i]->used_bytes() != expect[i])
            v.push_back(std::string("tier ") + to_string(static_cast<TierId>(i)) + " accounting mismatch: used=" +
                        std::to_string(tiers_[i]->used_bytes()) + " expected=" + std::to_string(expect[i]));
        if (tiers_[i]->used_bytes() > tiers_[i]->capacity_bytes())
            v.push_back(std::string("tier ") + to_string(static_cast<TierId>(i)) + " over capacity");
    }
    return v;
}

}  // namespace stateflow
