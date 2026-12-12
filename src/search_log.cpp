#include "search_log.hpp"
#include "candidates.hpp"
#include "fields.hpp"
#include "index_storage.hpp"
#include "ipc.hpp"
#include <ctime>
#include <limits>
#include <map>
#include <set>
#include <iostream>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <random>
#include <unistd.h>
namespace xs {
namespace {
constexpr std::int64_t day_ms = 86400000;
std::uint64_t checked_add(std::uint64_t a, std::uint64_t b) {
    require(b <= static_cast<std::uint64_t>(INT64_MAX) - a, "Search count overflow");
    return a + b;
}
void add_count(Xapian::WritableDatabase &db, Xapian::TermGenerator &indexer,
               const std::string &text, const std::string &bucket, std::uint64_t count,
               bool candidate) {
    const auto key = "Q" + bucket + ":" + text;
    auto found = db.postlist_begin(key);
    Xapian::Document doc;
    std::uint64_t total = 0;
    json data = {{"text", text}, {"count", 0}};
    if (found != db.postlist_end(key)) {
        doc = db.get_document(*found);
        data = json::parse(doc.get_data());
        total = data.at("count").get<std::uint64_t>();
    } else {
        doc.add_boolean_term(key);
        doc.add_boolean_term(bucket);
    }
    total = checked_add(total, count);
    data["count"] = total;
    if (candidate) {
        write_candidate(db, indexer, text, data);
        return;
    }
    doc.add_value(0, Xapian::sortable_serialise(static_cast<double>(total)));
    doc.add_value(1, text);
    doc.set_data(json{{"text", text}, {"count", total}}.dump());
    db.replace_document(key, doc);
}
} // namespace
bool log_maintenance_due(const json &layout, int days) {
    return layout.value("log_pruned_day", std::string()) != log_day(wall_time_ms()) ||
           layout.value("log_retention_days", 0) != days;
}
void apply_search_counts(Xapian::WritableDatabase &db, Xapian::TermGenerator &indexer,
                         const json &entries, int days, const std::function<bool()> &current) {
    const auto now = wall_time_ms();
    const auto cutoff = log_shift(log_day(now), 1 - days);
    const auto last_week = log_week(log_shift(log_day(now), -7));
    for (const auto &entry : entries) {
        if (!current())
            throw std::runtime_error("Search log owner or project was removed");
        const auto text = str(entry, "text"), day = str(entry, "day");
        const auto count = entry.at("count").get<std::uint64_t>();
        add_count(db, indexer, text, "T", count, true);
        if (day >= cutoff)
            add_count(db, indexer, text, "D" + day, count, false);
        const auto week = log_week(day);
        if (week >= last_week)
            add_count(db, indexer, text, "W" + week, count, false);
    }
}
void prune_search_counts(Xapian::WritableDatabase &db, int days,
                         const std::function<bool()> &current) {
    const auto now = wall_time_ms();
    const auto day = "D" + log_shift(log_day(now), 1 - days);
    const auto week = "W" + log_week(log_shift(log_day(now), -7));
    std::vector<std::string> expired;
    for (const auto &prefix : {std::string("D"), std::string("W")})
        for (auto term = db.allterms_begin(prefix); term != db.allterms_end(prefix); ++term) {
            if (!current())
                throw std::runtime_error("Search log owner or project was removed");
            if (*term < (prefix == "D" ? day : week))
                expired.push_back(*term);
        }
    for (const auto &term : expired) {
        // Check between bounded document deletions, rather than one uninterruptible posting list.
        while (true) {
            std::vector<Xapian::docid> ids;
            for (auto it = db.postlist_begin(term); it != db.postlist_end(term) && ids.size() < 128;
                 ++it)
                ids.push_back(*it);
            if (ids.empty())
                break;
            if (!current())
                throw std::runtime_error("Search log owner or project was removed");
            for (auto id : ids)
                db.delete_document(id);
        }
    }
}
json accept_search_counts(const Config &config, const json &message) {
    const auto project = str(message, "project"), source = str(message, "source");
    valid_name(project);
    require(source.size() <= 128 && source.find('\0') == std::string::npos, "Invalid log source");
    const auto created = message.at("created_ms").get<std::int64_t>();
    require(created >= wall_time_ms() - 60000 && created <= wall_time_ms() + 60000,
            "Expired search log batch");
    const auto sequence = message.at("sequence").get<std::int64_t>();
    require(sequence > 0, "Invalid log batch sequence");
    const auto &entries = message.at("entries");
    require(entries.is_array() && !entries.empty() && entries.size() <= 256, "Invalid log batch");
    for (const auto &entry : entries) {
        keys(entry, {"text", "day", "count"});
        const auto text = str(entry, "text"), day = str(entry, "day");
        require(!text.empty() && text.size() <= 180, "Log key exceeds 180 bytes");
        require(entry.contains("count") && entry["count"].is_number_integer() &&
                    entry["count"] > 0 && entry["count"] <= 1000000000,
                "Invalid log frequency");
        (void)log_week(day);
        require(day <= log_day(wall_time_ms()) && day >= log_shift(log_day(wall_time_ms()), -1),
                "Stale log batch");
    }
    ProjectDirectory directory(project_directory(config.root, project));
    ProjectGate gate(directory, false);
    Store store(project_directory(config.root, project));
    if (store.identity() != str(message, "identity"))
        return {{"status", 200}, {"obsolete", true}};
    store.begin();
    const auto receipt_key = "search_log.receipt." + source;
    auto previous = store.sql("SELECT value FROM metadata WHERE key=?");
    previous.bind(1, receipt_key);
    if (previous.step() &&
        json::parse(previous.text(0))["sequence"].get<std::int64_t>() >= sequence) {
        store.commit();
        return {{"status", 200}, {"duplicate", true}};
    }
    auto exists = store.sql("SELECT 1 FROM databases WHERE project=? AND name='log'");
    exists.bind(1, project);
    if (!exists.step()) {
        auto create =
            store.sql("INSERT INTO databases(project,name,role,layout) VALUES(?,'log','log',?)");
        create.bind(1, project).bind(2, initial_layout(store).dump()).step();
        directory.touch("reader.log.g1.lock");
        directory.touch("log.import.lock");
    }
    const auto state = store.database(project, "log");
    if (state["error"] != "")
        throw Error(503, "search_log_failed", "Search log importer requires retry");
    store.enqueue(project, "log", state["write_generation"].get<int>(), "search_log", entries,
                  json::object());
    auto receipt = store.sql("INSERT INTO metadata(key,value) VALUES(?,?) ON CONFLICT(key) DO "
                             "UPDATE SET value=excluded.value");
    receipt.bind(1, receipt_key)
        .bind(2, json{{"sequence", sequence}, {"time", wall_time_ms()}}.dump())
        .step();
    auto old = store.sql("SELECT key,value FROM metadata WHERE key LIKE 'search_log.receipt.%'");
    std::vector<std::string> expired;
    while (old.step())
        if (json::parse(old.text(1))["time"].get<std::int64_t>() < wall_time_ms() - day_ms)
            expired.push_back(old.text(0));
    for (const auto &key : expired) {
        auto remove = store.sql("DELETE FROM metadata WHERE key=?");
        remove.bind(1, key).step();
    }
    if (!directory.current())
        throw Error(404, "project_not_found", "Project was removed or replaced");
    store.commit();
    return {{"status", 200}};
}
json read_hot_rules(Store &store) {
    auto row = store.sql("SELECT value FROM metadata WHERE key='hot.rules'");
    if (row.step())
        return json::parse(row.text(0));
    return {{"rules", json::array()}};
}
json replace_hot_rules(Store &store, const ProjectDirectory &directory, json body) {
    keys(body, {"rules"});
    require(body.contains("rules") && body["rules"].is_array() && body["rules"].size() <= 256,
            "Expected an array of at most 256 hot search rules");
    std::set<std::string> seen;
    for (auto &rule : body["rules"]) {
        keys(rule, {"text", "blocked", "weight"});
        const auto text = str(rule, "text");
        require(text.size() <= 180, "Hot search text exceeds 180 bytes");
        std::string normalized;
        bool space = false;
        for (auto it = Xapian::Utf8Iterator(text); it != Xapian::Utf8Iterator(); ++it) {
            if (*it == '\t' || *it == '\r' || *it == '\n' ||
                Xapian::Unicode::get_category(*it) == Xapian::Unicode::SPACE_SEPARATOR) {
                space = !normalized.empty();
                continue;
            }
            if (space)
                normalized += ' ';
            space = false;
            Xapian::Unicode::append_utf8(normalized, Xapian::Unicode::tolower(*it));
        }
        valid_literal_term(normalized);
        require(seen.insert(normalized).second, "Duplicate hot search rule");
        rule["text"] = normalized;
        if (rule.contains("blocked"))
            require(rule["blocked"] == true && !rule.contains("weight"),
                    "Use blocked=true or weight, not both");
        else
            require(rule.contains("weight") && rule["weight"].is_number_integer() &&
                        rule["weight"] >= 1 && rule["weight"] <= 1000000000,
                    "Hot search weight must be an integer in 1..1000000000");
    }
    ProjectGate gate(directory, false);
    store.begin();
    auto save = store.sql("INSERT OR REPLACE INTO metadata(key,value) VALUES('hot.rules',?)");
    save.bind(1, body.dump()).step();
    if (!directory.current())
        throw Error(409, "project_changed", "Project changed during hot search rule update");
    store.commit();
    return body;
}
json read_hot_searches(const Config &config, const std::string &project, Store &store,
                       const json &body) {
    keys(body, {"period", "limit", "offset", "date"});
    const auto period = body.value("period", std::string("total"));
    require(period == "total" || period == "today" || period == "yesterday" || period == "week" ||
                period == "last_week" || period == "day",
            "Invalid hot search period");
    auto integer = [&](const char *key, int def, int max) {
        if (!body.contains(key))
            return def;
        require(body[key].is_number_integer() && body[key] >= 0 && body[key] <= max,
                "Invalid hot search page");
        return body[key].get<int>();
    };
    const auto limit = integer("limit", 10, 100), offset = integer("offset", 0, 10000);
    auto now = wall_time_ms();
    std::string date, bucket;
    if (period == "total")
        bucket = "T";
    else if (period == "week" || period == "last_week") {
        date = log_week(log_shift(log_day(now), period == "last_week" ? -7 : 0));
        bucket = "W" + date;
    } else {
        date = period == "day" ? str(body, "date")
                               : log_shift(log_day(now), period == "yesterday" ? -1 : 0);
        (void)log_week(date);
        require(date <= log_day(now), "Hot search date is in the future");
        if (period == "day")
            require(date >= log_shift(log_day(now), 1 - config.log_retention_days),
                    "Hot search date expired");
        bucket = "D" + date;
    }
    require(period == "day" || !body.contains("date"), "date is only valid for period=day");
    json result = {{"items", json::array()},
                   {"period", period},
                   {"timezone", config.log_timezone},
                   {"retention_days", config.log_retention_days},
                   {"limit", limit},
                   {"offset", offset}};
    if (!date.empty())
        result["date"] = date;
    auto exists = store.sql("SELECT 1 FROM databases WHERE project=? AND name='log'");
    exists.bind(1, project);
    std::optional<IndexReader> reader;
    if (exists.step()) {
        const auto state = store.database(project, "log");
        result["pending_batches"] = store.pending(project, "log").operations;
        result["failed"] = state["error"] != "";
        require(state["role"] == "log", "Invalid log role");
        if (state["applied"] != 0 && limit)
            reader.emplace(project_directory(config.root, project), online_components(state).front());
    }
    auto *db = reader ? &reader->database() : nullptr;
    if (!limit)
        return result;
    struct Item {
        std::string text;
        std::uint64_t count, score;
    };
    std::vector<Item> items;
    std::vector<Xapian::Query> excluded;
    const auto config_rules = read_hot_rules(store);
    for (const auto &rule : config_rules.at("rules")) {
        const auto text = str(rule, "text");
        const auto id = "Q" + bucket + ":" + text;
        // Reinsert weighted terms exactly once, including those without history.
        excluded.emplace_back(id);
        if (rule.contains("blocked"))
            continue;
        std::uint64_t count = 0;
        if (db) {
            auto it = db->postlist_begin(id);
            if (it != db->postlist_end(id)) {
                const auto entry = json::parse(db->get_document(*it).get_data());
                count = entry.at("count").get<std::uint64_t>();
            }
        }
        items.push_back({text, count, count + rule.at("weight").get<std::uint64_t>()});
    }
    // With N promoted entries at most N natural hits can be displaced. Fetch
    // only that extra window, even for deep pages, then merge before slicing.
    const auto skip = std::max(0, offset - static_cast<int>(items.size()));
    if (db) {
        using Query = Xapian::Query;
        Query query(Query::OP_AND, Query(bucket),
                    Query(Query::OP_VALUE_GE, 0, Xapian::sortable_serialise(1)));
        if (!excluded.empty())
            query = Query(Query::OP_AND_NOT, query,
                          Query(Query::OP_OR, excluded.begin(), excluded.end()));
        Xapian::Enquire enquire(*db);
        enquire.set_query(query);
        Xapian::MultiValueKeyMaker key;
        key.add_value(0, true);
        key.add_value(1);
        enquire.set_sort_by_key(&key, false);
        const auto matches = enquire.get_mset(skip, offset + limit - skip);
        for (auto it = matches.begin(); it != matches.end(); ++it) {
            const auto entry = json::parse(it.get_document().get_data());
            const auto count = entry.at("count").get<std::uint64_t>();
            items.push_back({str(entry, "text"), count, count});
        }
    }
    if (!excluded.empty())
        std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) {
            return a.score != b.score ? a.score > b.score : a.text < b.text;
        });
    const auto end = std::min<std::size_t>(items.size(), offset - skip + limit);
    for (std::size_t i = offset - skip; i < end; ++i)
        result["items"].push_back({{"text", items[i].text}, {"count", items[i].count}});
    return result;
}
struct SearchLogClient::Impl {
    Config config;
    std::string source;
    std::mutex mutex;
    std::condition_variable wake;
    std::map<std::tuple<std::string, std::string, std::string, std::string>, std::uint64_t> pending;
    std::size_t bytes = 0;
    bool stopping = false;
    std::chrono::steady_clock::time_point stop_deadline;
    std::uint64_t sequence = 0, dropped = 0, persisted = 0, obsolete = 0, in_flight = 0;
    std::thread thread;
    explicit Impl(const Config &value) : config(value) {
        std::random_device random;
        source = config.runtime ? std::to_string(getpid()) + "-" + std::to_string(random()) + "-" +
                                      std::to_string(random())
                                : "";
        thread = std::thread([this] { run(); });
    }
    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            stop_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        }
        wake.notify_one();
        thread.join();
        if (dropped)
            std::cerr << "search log events dropped: " << dropped << '\n';
    }
    bool record(const json &entry) {
        const auto project = str(entry, "project"), identity = str(entry, "identity"),
                   text = str(entry, "text");
        auto key = std::make_tuple(project, identity, log_day(wall_time_ms()), text);
        std::lock_guard<std::mutex> lock(mutex);
        if (stopping)
            return false;
        auto existing = pending.find(key);
        if (existing != pending.end()) {
            ++existing->second;
            return true;
        }
        if (pending.size() >= 4096 || bytes + text.size() > 1024 * 1024) {
            ++dropped;
            return false;
        }
        pending.emplace(std::move(key), 1);
        bytes += text.size();
        wake.notify_one();
        return true;
    }
    void run() noexcept {
        try {
            std::unique_lock<std::mutex> lock(mutex);
            std::size_t burst_remaining = 0;
            std::string last_project, last_identity;
            while (true) {
                if (pending.empty())
                    burst_remaining = 0;
                wake.wait(lock, [&] { return stopping || !pending.empty(); });
                if (stopping &&
                    (pending.empty() || std::chrono::steady_clock::now() >= stop_deadline)) {
                    for (const auto &entry : pending)
                        dropped += entry.second;
                    pending.clear();
                    return;
                }
                if (!burst_remaining && !stopping && pending.size() < 256)
                    wake.wait_for(lock, std::chrono::seconds(config.log_flush_seconds),
                                  [&] { return stopping || pending.size() >= 256; });
                if (!burst_remaining)
                    burst_remaining = pending.size();
                auto cursor = pending.upper_bound(std::make_tuple(
                    last_project, last_identity, std::string(1, '\xff'), std::string()));
                if (cursor == pending.end())
                    cursor = pending.begin();
                const auto project = std::get<0>(cursor->first),
                           identity = std::get<1>(cursor->first);
                last_project = project;
                last_identity = identity;
                json entries = json::array();
                for (auto it = cursor; it != pending.end() && entries.size() < 256;) {
                    const auto &[p, instance, day, text] = it->first;
                    if (p != project || instance != identity)
                        break;
                    entries.push_back({{"text", text}, {"day", day}, {"count", it->second}});
                    bytes -= text.size();
                    it = pending.erase(it);
                }
                burst_remaining -= std::min(burst_remaining, entries.size());
                json message = {{"type", "search_logs"},       {"project", project},
                                {"identity", identity},        {"source", source},
                                {"sequence", ++sequence},      {"entries", entries},
                                {"created_ms", wall_time_ms()}};
                in_flight = 0;
                for (const auto &entry : entries)
                    in_flight += entry["count"].get<std::uint64_t>();
                lock.unlock();
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                bool success = false, removed = false;
                do {
                    try {
                        auto reply = coordinator_call(config.root, message, 1000);
                        if (reply.value("status", 500) == 200 ||
                            reply.value("status", 500) == 404) {
                            success = true;
                            removed =
                                reply.value("status", 500) == 404 || reply.value("obsolete", false);
                            break;
                        }
                    } catch (const std::exception &) {
                    }
                    lock.lock();
                    const bool stop = stopping;
                    if (!stop)
                        wake.wait_for(lock, std::chrono::seconds(1), [&] { return stopping; });
                    lock.unlock();
                    if (stop)
                        break;
                } while (std::chrono::steady_clock::now() < deadline);
                lock.lock();
                if (!success)
                    dropped += in_flight;
                else if (removed)
                    obsolete += in_flight;
                else
                    persisted += in_flight;
                in_flight = 0;
            }
        } catch (const std::exception &e) {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            dropped += in_flight;
            in_flight = 0;
            for (const auto &entry : pending)
                dropped += entry.second;
            pending.clear();
            bytes = 0;
            std::cerr << "search log client stopped: " << e.what() << '\n';
        }
    }
};
SearchLogClient::SearchLogClient(const Config &config) : impl_(std::make_unique<Impl>(config)) {
}
SearchLogClient::~SearchLogClient() = default;
json SearchLogClient::statistics() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::uint64_t buffered = 0;
    for (const auto &entry : impl_->pending)
        buffered += entry.second;
    return {{"worker", getpid()},
            {"flush_seconds", impl_->config.log_flush_seconds},
            {"buffered_keys", impl_->pending.size()},
            {"buffered_events", buffered},
            {"buffered_bytes", impl_->bytes},
            {"in_flight_events", impl_->in_flight},
            {"persisted_events", impl_->persisted},
            {"dropped_events", impl_->dropped},
            {"obsolete_events", impl_->obsolete}};
}
bool SearchLogClient::record(const json &entry) noexcept {
    try {
        return impl_->record(entry);
    } catch (...) {
        return false;
    }
}
} // namespace xs
