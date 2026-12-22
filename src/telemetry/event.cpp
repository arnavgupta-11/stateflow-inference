// SPDX-License-Identifier: Apache-2.0
#include "stateflow/event.hpp"

#include <sstream>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <optional>
#include <mutex>
#include <memory>
#include <ios>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "stateflow/json.hpp"

#ifdef STATEFLOW_HAVE_SQLITE
#include <sqlite3.h>
#endif

namespace stateflow {

namespace {
constexpr std::array<const char*, 11> kEventNames = {
    "BLOCK_CREATED",          "BLOCK_STORED",          "BLOCK_PROMOTED",       "BLOCK_DEMOTED",
    "BLOCK_REMOVED",          "BLOCK_TRANSFER_STARTED", "BLOCK_TRANSFER_COMPLETED", "BLOCK_TRANSFER_FAILED",
    "WORKER_REGISTERED",      "WORKER_REMOVED",         "CACHE_RESET",
};
}

const char* to_string(EventType t) { return kEventNames[static_cast<std::size_t>(t)]; }

std::optional<EventType> event_type_from_string(const std::string& s) {
    for (std::size_t i = 0; i < kEventNames.size(); ++i)
        if (s == kEventNames[i]) return static_cast<EventType>(i);
    return std::nullopt;
}

void EventBus::subscribe(Handler h) {
    std::lock_guard lk(mu_);
    handlers_.push_back(std::move(h));
}

void EventBus::publish(const CacheEvent& e) {
    std::vector<Handler> hs;
    {
        std::lock_guard lk(mu_);
        ++published_;
        hs = handlers_;
    }
    for (auto& h : hs) h(e);
}

uint64_t EventBus::published() const {
    std::lock_guard lk(mu_);
    return published_;
}

void EventRecorder::publish(const CacheEvent& e) {
    std::lock_guard lk(mu_);
    events_.push_back(e);
}
std::vector<CacheEvent> EventRecorder::events() const {
    std::lock_guard lk(mu_);
    return events_;
}
void EventRecorder::clear() {
    std::lock_guard lk(mu_);
    events_.clear();
}

// ---------------- EventJournal ----------------

namespace {
json::Value event_to_json(const CacheEvent& e) {
    json::Value v;
    v.set("type", to_string(e.type));
    v.set("worker", e.worker.value);
    v.set("hash", e.hash.hex());
    v.set("parent", e.parent.hex());
    v.set("model", e.model_digest.hex());
    v.set("tier", static_cast<int>(e.tier));
    v.set("source_tier", static_cast<int>(e.source_tier));
    v.set("tokens", e.token_count);
    v.set("seq", e.sequence);
    v.set("gen", e.generation);
    v.set("ts", e.timestamp);
    return v;
}

CacheEvent event_from_json(const json::Value& v) {
    CacheEvent e;
    auto t = event_type_from_string(v.get_string("type"));
    if (!t) throw std::runtime_error("journal: unknown event type");
    e.type = *t;
    e.worker = WorkerId(static_cast<uint32_t>(v.get_int("worker")));
    e.hash = BlockHash::from_hex(v.get_string("hash")).value_or(BlockHash{});
    e.parent = BlockHash::from_hex(v.get_string("parent")).value_or(BlockHash{});
    e.model_digest = BlockHash::from_hex(v.get_string("model")).value_or(BlockHash{});
    e.tier = static_cast<TierId>(v.get_int("tier"));
    e.source_tier = static_cast<TierId>(v.get_int("source_tier"));
    e.token_count = static_cast<uint32_t>(v.get_int("tokens"));
    e.sequence = static_cast<uint64_t>(v.get_int("seq"));
    e.generation = static_cast<uint64_t>(v.get_int("gen"));
    e.timestamp = v.get_int("ts");
    return e;
}

bool is_sqlite_path(const std::string& path) {
    auto ends_with = [&](const char* suf) {
        std::string s(suf);
        return path.size() >= s.size() && path.compare(path.size() - s.size(), s.size(), s) == 0;
    };
    return ends_with(".db") || ends_with(".sqlite") || ends_with(".sqlite3");
}
}  // namespace

struct EventJournal::Impl {
    std::mutex mu;
    std::ofstream jsonl;
#ifdef STATEFLOW_HAVE_SQLITE
    sqlite3* db = nullptr;
    sqlite3_stmt* insert = nullptr;
    uint64_t pending = 0;
#endif
};

bool EventJournal::sqlite_available() {
#ifdef STATEFLOW_HAVE_SQLITE
    return true;
#else
    return false;
#endif
}

std::unique_ptr<EventJournal> EventJournal::open(const std::string& path) {
    std::unique_ptr<EventJournal> j(new EventJournal());
    j->impl_ = std::make_unique<Impl>();
    if (is_sqlite_path(path)) {
#ifdef STATEFLOW_HAVE_SQLITE
        if (sqlite3_open(path.c_str(), &j->impl_->db) != SQLITE_OK)
            throw std::runtime_error("journal: cannot open sqlite db " + path);
        const char* ddl =
            "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;"
            "CREATE TABLE IF NOT EXISTS events (id INTEGER PRIMARY KEY AUTOINCREMENT, type TEXT NOT NULL,"
            " worker INTEGER, hash TEXT, parent TEXT, model TEXT, tier INTEGER, source_tier INTEGER,"
            " tokens INTEGER, seq INTEGER, gen INTEGER, ts INTEGER);"
            "CREATE INDEX IF NOT EXISTS events_worker_seq ON events(worker, seq);"
            "BEGIN;";
        if (sqlite3_exec(j->impl_->db, ddl, nullptr, nullptr, nullptr) != SQLITE_OK)
            throw std::runtime_error("journal: schema creation failed");
        sqlite3_prepare_v2(j->impl_->db,
                           "INSERT INTO events(type,worker,hash,parent,model,tier,source_tier,tokens,seq,gen,ts)"
                           " VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                           -1, &j->impl_->insert, nullptr);
        return j;
#else
        throw std::runtime_error("journal: StateFlow was built without SQLite; use a .jsonl journal path");
#endif
    }
    j->impl_->jsonl.open(path, std::ios::out | std::ios::trunc);
    if (!j->impl_->jsonl) throw std::runtime_error("journal: cannot open " + path);
    return j;
}

EventJournal::~EventJournal() {
    if (!impl_) return;
    flush();
#ifdef STATEFLOW_HAVE_SQLITE
    if (impl_->insert) sqlite3_finalize(impl_->insert);
    if (impl_->db) {
        sqlite3_exec(impl_->db, "COMMIT;", nullptr, nullptr, nullptr);
        sqlite3_close(impl_->db);
    }
#endif
}

void EventJournal::publish(const CacheEvent& e) {
    std::lock_guard lk(impl_->mu);
#ifdef STATEFLOW_HAVE_SQLITE
    if (impl_->db) {
        auto* s = impl_->insert;
        std::string hash = e.hash.hex(), parent = e.parent.hex(), model = e.model_digest.hex();
        sqlite3_bind_text(s, 1, to_string(e.type), -1, SQLITE_STATIC);
        sqlite3_bind_int64(s, 2, e.worker.value);
        sqlite3_bind_text(s, 3, hash.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 4, parent.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 5, model.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(s, 6, static_cast<int>(e.tier));
        sqlite3_bind_int(s, 7, static_cast<int>(e.source_tier));
        sqlite3_bind_int64(s, 8, e.token_count);
        sqlite3_bind_int64(s, 9, static_cast<sqlite3_int64>(e.sequence));
        sqlite3_bind_int64(s, 10, static_cast<sqlite3_int64>(e.generation));
        sqlite3_bind_int64(s, 11, e.timestamp);
        sqlite3_step(s);
        sqlite3_reset(s);
        if (++impl_->pending >= 5000) {  // batch commits for throughput
            sqlite3_exec(impl_->db, "COMMIT; BEGIN;", nullptr, nullptr, nullptr);
            impl_->pending = 0;
        }
        return;
    }
#endif
    impl_->jsonl << event_to_json(e).dump() << '\n';
}

void EventJournal::flush() {
    std::lock_guard lk(impl_->mu);
#ifdef STATEFLOW_HAVE_SQLITE
    if (impl_->db) {
        sqlite3_exec(impl_->db, "COMMIT; BEGIN;", nullptr, nullptr, nullptr);
        impl_->pending = 0;
        return;
    }
#endif
    impl_->jsonl.flush();
}

std::vector<CacheEvent> EventJournal::read_all(const std::string& path) {
    std::vector<CacheEvent> out;
    if (is_sqlite_path(path)) {
#ifdef STATEFLOW_HAVE_SQLITE
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
            throw std::runtime_error("journal: cannot open " + path);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db,
                           "SELECT type,worker,hash,parent,model,tier,source_tier,tokens,seq,gen,ts FROM events"
                           " ORDER BY id",
                           -1, &st, nullptr);
        while (sqlite3_step(st) == SQLITE_ROW) {
            CacheEvent e;
            e.type = event_type_from_string(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)))
                         .value_or(EventType::BlockCreated);
            e.worker = WorkerId(static_cast<uint32_t>(sqlite3_column_int64(st, 1)));
            auto txt = [&](int c) { return std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, c))); };
            e.hash = BlockHash::from_hex(txt(2)).value_or(BlockHash{});
            e.parent = BlockHash::from_hex(txt(3)).value_or(BlockHash{});
            e.model_digest = BlockHash::from_hex(txt(4)).value_or(BlockHash{});
            e.tier = static_cast<TierId>(sqlite3_column_int(st, 5));
            e.source_tier = static_cast<TierId>(sqlite3_column_int(st, 6));
            e.token_count = static_cast<uint32_t>(sqlite3_column_int64(st, 7));
            e.sequence = static_cast<uint64_t>(sqlite3_column_int64(st, 8));
            e.generation = static_cast<uint64_t>(sqlite3_column_int64(st, 9));
            e.timestamp = sqlite3_column_int64(st, 10);
            out.push_back(e);
        }
        sqlite3_finalize(st);
        sqlite3_close(db);
        return out;
#else
        throw std::runtime_error("journal: built without SQLite");
#endif
    }
    std::ifstream in(path);
    if (!in) throw std::runtime_error("journal: cannot open " + path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        out.push_back(event_from_json(json::parse(line)));
    }
    return out;
}

}  // namespace stateflow
