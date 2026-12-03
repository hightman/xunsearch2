#include "candidates.hpp"
#include "index_storage.hpp"
#include "dictionary.hpp"
#include "pinyin.hpp"
#include <limits>
#include <map>
namespace xs {
namespace {
constexpr std::size_t chunk_limit = 512;
void put_state(Store &store, const json &state) {
    auto update = store.sql("INSERT INTO metadata(key,value) VALUES('candidates.state',?) ON "
                            "CONFLICT(key) DO UPDATE SET value=excluded.value");
    update.bind(1, state.dump()).step();
}
json initialize(Store &store) {
    auto state = candidate_state(store);
    if (!state.is_null())
        return state;
    store.exec("CREATE TABLE candidate_dirty(term TEXT PRIMARY KEY,sequence INTEGER NOT NULL);");
    state = {{"epoch", store.new_id()},  {"full_requested", true},
             {"dirty_full", false},      {"last_full_ms", 0},
             {"last_incremental_ms", 0}, {"incremental_requested", false}};
    put_state(store, state);
    return state;
}
void ensure_log(Store &store, const std::string &project, const ProjectDirectory &directory) {
    auto found = store.sql("SELECT 1 FROM databases WHERE name='log' AND project=?");
    found.bind(1, project);
    if (found.step())
        return;
    auto create =
        store.sql("INSERT INTO databases(project,name,role,layout) VALUES(?,'log','log',?)");
    create.bind(1, project).bind(2, initial_layout(store).dump()).step();
    directory.touch("reader.log.g1.lock");
    directory.touch("log.import.lock");
}
std::optional<Xapian::Document> find_document(const Xapian::Database &db, const std::string &key) {
    auto posting = db.postlist_begin(key);
    if (posting == db.postlist_end(key))
        return std::nullopt;
    return db.get_document(*posting);
}
std::string display_text(const std::string &key) {
    return key;
}
void update_business(Xapian::WritableDatabase &db, Xapian::TermGenerator &indexer,
                     const std::string &key, std::int64_t delta, const std::string &generation,
                     const std::string &epoch, bool reset) {
    const auto existing = find_document(db, "QT:" + key);
    json data = existing ? json::parse(existing->get_data()) : json{{"text", key}, {"count", 0}};
    auto count = reset && data.value("business_generation", std::string()) != generation
                     ? 0
                     : data.value("business_count", std::int64_t(0));
    require(delta >= -count && (delta <= 0 || count <= INT64_MAX - delta),
            "Invalid candidate source frequency");
    data["business_count"] = count + delta;
    data["business_generation"] = generation;
    write_candidate(db, indexer, key, data, epoch);
}
} // namespace
std::string candidate_key(const std::string &term) {
    if (term.size() < 2 || term.size() > 180 || (term.front() >= 'A' && term.front() <= 'Z'))
        return {};
    bool letter = false;
    for (auto it = Xapian::Utf8Iterator(term); it != Xapian::Utf8Iterator(); ++it) {
        const auto category = Xapian::Unicode::get_category(*it);
        if (category == Xapian::Unicode::CONTROL || category == Xapian::Unicode::FORMAT ||
            category == Xapian::Unicode::SURROGATE)
            return {};
        if (category >= Xapian::Unicode::UPPERCASE_LETTER &&
            category <= Xapian::Unicode::OTHER_LETTER)
            letter = true;
    }
    if (!letter)
        return {};
    std::string result;
    bool space = false;
    for (char c : Xapian::Unicode::tolower(term)) {
        if (c == ' ') {
            space = !result.empty();
            continue;
        }
        if (space) {
            result += ' ';
            space = false;
        }
        result += c;
    }
    return result;
}
void CandidateChanges::capture(const Xapian::Document &doc) {
    if (!enabled || full)
        return;
    for (auto term = doc.termlist_begin(); term != doc.termlist_end(); ++term) {
        if (!candidate_key(*term).empty())
            terms.insert(*term);
        if (terms.size() > 4096) {
            full = true;
            terms.clear();
            break;
        }
    }
}
void CandidateChanges::capture(const Xapian::Database &db, const std::string &key) {
    if (!enabled || full)
        return;
    if (auto document = find_document(db, key))
        capture(*document);
}
void CandidateChanges::restore(const json &record, int generation, std::int64_t sequence) {
    if (!enabled || full)
        return;
    auto rescan = [&] {
        full = true;
        terms.clear();
    };
    if (!record.is_object() || record.value("generation", json()) != generation ||
        record.value("sequence", json()) != sequence || !record.contains("full") ||
        !record["full"].is_boolean() || !record.contains("terms") || !record["terms"].is_array() ||
        record["terms"].size() > 4096 || record["full"] == true) {
        rescan();
        return;
    }
    for (const auto &term : record["terms"]) {
        if (!term.is_string() || term.get_ref<const std::string &>().empty() ||
            candidate_key(term.get_ref<const std::string &>()) != term) {
            rescan();
            return;
        }
        terms.insert(term.get<std::string>());
        if (terms.size() > 4096) {
            rescan();
            return;
        }
    }
}
json CandidateChanges::data(int generation, std::int64_t sequence) const {
    return {{"generation", generation}, {"sequence", sequence}, {"full", full}, {"terms", terms}};
}
json candidate_state(Store &store) {
    auto value = store.sql("SELECT value FROM metadata WHERE key='candidates.state'");
    if (!value.step())
        return nullptr;
    return json::parse(value.text(0));
}
void reset_candidate_source(Store &store) {
    auto state = initialize(store);
    state["epoch"] = store.new_id();
    state["full_requested"] = true;
    state["dirty_full"] = false;
    state.erase("job");
    store.exec("DELETE FROM candidate_dirty");
    put_state(store, state);
}
void note_candidate_changes(Store &store, std::int64_t sequence, const json &changes) {
    auto state = initialize(store);
    if (changes.value("full", false))
        state["dirty_full"] = true;
    if (!state.value("full_requested", false) && !state.value("dirty_full", false)) {
        for (const auto &term : changes.at("terms")) {
            auto change =
                store.sql("INSERT INTO candidate_dirty(term,sequence) VALUES(?,?) ON "
                          "CONFLICT(term) DO UPDATE SET sequence=max(sequence,excluded.sequence)");
            change.bind(1, term.get<std::string>()).bind(2, sequence).step();
        }
        auto size = store.sql(
            "SELECT count(*),coalesce(sum(length(CAST(term AS BLOB))),0) FROM candidate_dirty");
        size.step();
        if (size.number(0) > 100000 || size.number(1) > 8 * 1024 * 1024)
            state["dirty_full"] = true;
    }
    if (state.value("dirty_full", false))
        store.exec("DELETE FROM candidate_dirty");
    put_state(store, state);
}
bool candidates_due(Store &store, const std::string &project, const Config &config) {
    const auto state = candidate_state(store);
    if (state.is_null())
        return true;
    if (state.contains("job"))
        return false;
    const auto primary = store.primary(project);
    auto log = store.sql("SELECT 1 FROM databases WHERE project=? AND name='log'");
    log.bind(1, project);
    const bool has_data = primary["layout"].value("delta_documents", std::int64_t(0)) > 0 ||
                          primary["layout"].contains("archive") || log.step();
    if (!has_data && !state.value("refresh_requested", false))
        return false;
    const auto now = wall_time_ms();
    const auto full_started = state.value("last_full_started_ms", std::int64_t(0));
    if (state.value("completed_recipe", std::string()) != auxiliary_recipe() ||
        state.value("full_requested", false) || !state.value("last_full_ms", std::int64_t(0)) ||
        now < full_started ||
        now - full_started >= static_cast<std::int64_t>(config.candidate_full_seconds) * 1000)
        return true;
    if (state.value("incremental_requested", false))
        return true;
    const auto incremental_started = state.value("last_incremental_started_ms", std::int64_t(0));
    if (now >= incremental_started &&
        now - incremental_started <
            static_cast<std::int64_t>(config.candidate_update_seconds) * 1000)
        return false;
    if (state.value("dirty_full", false))
        return true;
    auto dirty = store.sql("SELECT 1 FROM candidate_dirty LIMIT 1");
    return dirty.step();
}
json schedule_candidates(const Config &config, const json &message) {
    const auto project = str(message, "project");
    valid_name(project);
    ProjectDirectory directory(project_directory(config.root, project));
    ProjectGate gate(directory, false, false);
    if (!gate.locked())
        return {{"status", 200}};
    Store store(project_directory(config.root, project));
    if (store.identity() != str(message, "identity"))
        return {{"status", 200}};
    store.begin();
    auto state = initialize(store);
    if (candidates_due(store, project, config)) {
        const auto now = wall_time_ms();
        const bool full = state.value("completed_recipe", std::string()) != auxiliary_recipe() ||
                          state.value("full_requested", false) ||
                          state.value("dirty_full", false) ||
                          !state.value("last_full_ms", std::int64_t(0)) ||
                          now < state.value("last_full_started_ms", std::int64_t(0)) ||
                          now - state.value("last_full_started_ms", std::int64_t(0)) >=
                              static_cast<std::int64_t>(config.candidate_full_seconds) * 1000;
        const auto sequence = store.primary(project)["applied"].get<std::int64_t>();
        state["job"] = {{"id", store.new_id()},    {"kind", full ? "full" : "incremental"},
                        {"epoch", state["epoch"]}, {"recipe", auxiliary_recipe()},
                        {"watermark", sequence},   {"started_ms", now}};
        if (full) {
            auto clear = store.sql("DELETE FROM candidate_dirty WHERE sequence<=?");
            clear.bind(1, sequence).step();
            state["full_requested"] = false;
            state["dirty_full"] = false;
        }
        state["incremental_requested"] = false;
        state["refresh_requested"] = false;
        ensure_log(store, project, directory);
        put_state(store, state);
    }
    store.commit();
    return {{"status", 200}};
}
void candidate_progress(Store &store, const json &message) {
    auto state = candidate_state(store);
    if (state.is_null() || !state.contains("job") || state["job"]["id"] != message.at("job"))
        return;
    const auto job = state["job"];
    if (job["kind"] == "incremental") {
        for (const auto &term : message.at("terms")) {
            auto remove = store.sql("DELETE FROM candidate_dirty WHERE term=? AND sequence<=?");
            remove.bind(1, term.get<std::string>())
                .bind(2, job["watermark"].get<std::int64_t>())
                .step();
        }
    }
    if (message.value("done", false)) {
        const auto started = job["started_ms"].get<std::int64_t>();
        if (job["kind"] == "full") {
            state["last_full_ms"] = wall_time_ms();
            state["completed_full"] = job["id"];
            state["completed_epoch"] = job["epoch"];
            state["completed_recipe"] = job["recipe"];
            state["last_full_started_ms"] = started;
        }
        state["last_incremental_ms"] = wall_time_ms();
        state["last_incremental_started_ms"] = started;
        state.erase("job");
    } else {
        state["job"]["progress"] = message.at("progress");
    }
    put_state(store, state);
}
void request_candidate_refresh(Store &store, const std::string &kind) {
    auto state = initialize(store);
    if (kind == "full")
        state["full_requested"] = true;
    else
        state["incremental_requested"] = true;
    state["refresh_requested"] = true;
    put_state(store, state);
}
json candidate_status(Store &store, const Config &config) {
    const auto state = candidate_state(store);
    json result = {{"ready", false},
                   {"failed", false},
                   {"dirty_terms", 0},
                   {"update_seconds", config.candidate_update_seconds},
                   {"full_seconds", config.candidate_full_seconds},
                   {"job", nullptr}};
    if (state.is_null())
        return result;
    auto dirty = store.sql("SELECT count(*) FROM candidate_dirty");
    dirty.step();
    result["dirty_terms"] = dirty.number(0);
    result["ready"] = state.value("last_full_ms", std::int64_t(0)) > 0 &&
                      state.value("completed_epoch", std::string()) == state["epoch"] &&
                      state.value("completed_recipe", std::string()) == auxiliary_recipe();
    auto log = store.sql("SELECT error FROM databases WHERE name='log'");
    result["failed"] = log.step() && log.text(0) != "";
    result["full_pending"] = state.value("full_requested", false) ||
                             state.value("dirty_full", false) ||
                             state.value("completed_recipe", std::string()) != auxiliary_recipe();
    result["incremental_pending"] = state.value("incremental_requested", false);
    result["last_full_ms"] = state.value("last_full_ms", std::int64_t(0));
    result["last_incremental_ms"] = state.value("last_incremental_ms", std::int64_t(0));
    if (state.contains("job"))
        result["job"] = {{"kind", state["job"]["kind"]},
                         {"progress", state["job"].value("progress", json::object())}};
    return result;
}
void write_candidate(Xapian::WritableDatabase &db, Xapian::TermGenerator &indexer,
                     const std::string &key, const json &data, const std::string &epoch) {
    const auto identity = "QT:" + key;
    auto old = find_document(db, identity);
    if (data.value("count", std::uint64_t(0)) == 0 &&
        data.value("business_count", std::int64_t(0)) == 0) {
        if (old) {
            const auto previous = json::parse(old->get_data());
            for (const auto &word : previous.value("spellings", json::array()))
                db.remove_spelling(word.get<std::string>(), 1);
            db.delete_document(identity);
        }
        return;
    }
    Xapian::Document doc = old.value_or(Xapian::Document());
    json value = data;
    if (!old || !value.contains("derived_epoch") ||
        (!epoch.empty() && value["derived_epoch"] != epoch)) {
        if (old) {
            const auto previous = json::parse(old->get_data());
            for (const auto &word : previous.value("spellings", json::array()))
                db.remove_spelling(word.get<std::string>(), 1);
        }
        doc.clear_terms();
        doc.add_boolean_term(identity);
        doc.add_boolean_term("T");
        const auto display = display_text(key);
        doc.add_boolean_term("K" + display);
        std::string prefix;
        unsigned count = 0;
        for (auto it = Xapian::Utf8Iterator(display); it != Xapian::Utf8Iterator() && count < 32;
             ++it, ++count) {
            Xapian::Unicode::append_utf8(prefix, *it);
            doc.add_boolean_term("C" + prefix);
        }
        indexer.set_document(doc);
        indexer.index_text_without_positions(key, 1, "R");
        // Existing documents retain their database backend. Do not let a reused
        // TermGenerator keep that backend's write lock across importer batches.
        indexer.set_document(Xapian::Document());
        json spellings = json::array();
        for (auto term = doc.termlist_begin(); term != doc.termlist_end(); ++term) {
            if ((*term).size() > 2 && (*term)[0] == 'R') {
                const auto word = (*term).substr(1);
                db.add_spelling(word, 1);
                spellings.push_back(word);
            }
        }
        std::set<std::string> phonetic_words;
        auto prefixes = [&](const std::string &ns, const std::string &text) {
            if (text.empty() || text.size() > 180)
                return;
            doc.add_boolean_term(ns + "=" + text);
            std::string prefix;
            unsigned length = 0;
            for (auto it = Xapian::Utf8Iterator(text); it != Xapian::Utf8Iterator() && length < 32;
                 ++it, ++length) {
                Xapian::Unicode::append_utf8(prefix, *it);
                doc.add_boolean_term(ns + prefix);
            }
        };
        for (const auto &phonetic : phonetics(key)) {
            prefixes("P", phonetic.full);
            prefixes("B", phonetic.initials);
            prefixes("F", phonetic.fuzzy);
            if (phonetic.full != key && phonetic.full.size() <= 180)
                phonetic_words.insert(phonetic.full);
        }
        for (const auto &word : phonetic_words) {
            if (std::find(spellings.begin(), spellings.end(), json(word)) != spellings.end())
                continue;
            db.add_spelling(word, 1);
            spellings.push_back(word);
        }
        value["spellings"] = spellings;
        value["derived_epoch"] = epoch;
    }
    doc.add_value(
        0, Xapian::sortable_serialise(static_cast<double>(value.at("count").get<std::uint64_t>())));
    doc.add_value(1, key);
    doc.add_value(2, Xapian::sortable_serialise(
                         static_cast<double>(value.value("business_count", std::int64_t(0)))));
    doc.set_data(value.dump());
    db.replace_document(identity, doc);
}
bool candidate_chunk(Store &store, const std::string &project, ProjectDirectory &directory,
                     Xapian::WritableDatabase &db, Xapian::TermGenerator &indexer,
                     const std::function<bool()> &current,
                     const std::function<json(const json &)> &report) {
    auto state = candidate_state(store);
    if (state.is_null() || !state.contains("job"))
        return false;
    const auto job = state["job"];
    const auto uid = str(job, "id"), epoch = str(job, "epoch") + ":" + str(job, "recipe");
    json progress;
    const auto saved = db.get_metadata("xs.candidate_progress");
    if (!saved.empty())
        progress = json::parse(saved);
    if (!progress.is_object() || progress.value("job", std::string()) != uid)
        progress = {{"job", uid},
                    {"stage", job["kind"] == "full" ? "scan" : "incremental"},
                    {"after", ""},
                    {"document", 0}};
    json handled = json::array();
    bool done = false;
    db.begin_transaction();
    try {
        {
            ProjectGate source_gate(directory, false);
            state = candidate_state(store);
            if (!current() || state.is_null() || !state.contains("job") ||
                state["job"]["id"] != uid) {
                db.cancel_transaction();
                return false;
            }
            const auto primary = store.primary(project);
            if (pending_write(".", primary)) {
                db.cancel_transaction();
                return false;
            }
            configure_scws2(indexer, dictionary_path(".", primary["layout"].value("dictionary",
                                                                                  std::string())));
            Xapian::Database business;
            for (const auto &component : online_components(primary))
                business.add_database(Xapian::Database(locate_index(".", component).string()));
            const auto stage = str(progress, "stage");
            if (stage == "scan") {
                const auto after = str(progress, "after");
                auto term = business.allterms_begin();
                if (!after.empty() && term != business.allterms_end())
                    term.skip_to(after);
                std::size_t visited = 0;
                while (term != business.allterms_end() && visited < chunk_limit) {
                    const auto raw = *term;
                    if (!after.empty() && raw <= after) {
                        ++term;
                        continue;
                    }
                    if (!raw.empty() && raw[0] >= 'A' && raw[0] <= 'Z') {
                        term.skip_to("[");
                        continue;
                    }
                    if (!current())
                        throw std::runtime_error("Candidate owner or project was removed");
                    progress["after"] = raw;
                    ++visited;
                    const auto key = candidate_key(raw);
                    if (!key.empty()) {
                        const auto frequency = term.get_termfreq();
                        update_business(db, indexer, key, frequency, uid, epoch, true);
                        Xapian::Document source;
                        source.add_boolean_term("S");
                        source.add_boolean_term("QS:" + raw);
                        source.set_data(
                            json{{"key", key}, {"frequency", frequency}, {"generation", uid}}
                                .dump());
                        db.replace_document("QS:" + raw, source);
                    }
                    ++term;
                }
                if (term == business.allterms_end()) {
                    progress["stage"] = "source_prune";
                    progress["document"] = 0;
                }
            } else if (stage == "incremental") {
                auto changes = store.sql(
                    "SELECT term FROM candidate_dirty WHERE sequence<=? ORDER BY term LIMIT 512");
                changes.bind(1, job["watermark"].get<std::int64_t>());
                std::vector<std::string> terms;
                while (changes.step())
                    terms.push_back(changes.text(0));
                for (const auto &raw : terms) {
                    if (!current())
                        throw std::runtime_error("Candidate owner or project was removed");
                    const auto source_id = "QS:" + raw;
                    const auto previous = find_document(db, source_id);
                    if (previous) {
                        const auto source = json::parse(previous->get_data());
                        update_business(db, indexer, str(source, "key"),
                                        -source["frequency"].get<std::int64_t>(),
                                        state.value("completed_full", std::string()), epoch, false);
                    }
                    const auto key = candidate_key(raw);
                    const auto frequency = business.get_termfreq(raw);
                    if (!key.empty() && frequency) {
                        update_business(db, indexer, key, frequency,
                                        state.value("completed_full", std::string()), epoch, false);
                        Xapian::Document source;
                        source.add_boolean_term("S");
                        source.add_boolean_term(source_id);
                        source.set_data(
                            json{{"key", key},
                                 {"frequency", frequency},
                                 {"generation", state.value("completed_full", std::string())}}
                                .dump());
                        db.replace_document(source_id, source);
                    } else
                        db.delete_document(source_id);
                    handled.push_back(raw);
                }
                done = terms.size() < chunk_limit;
            } else {
                const bool sources = stage == "source_prune";
                const auto tag = sources ? "S" : "T";
                auto posting = db.postlist_begin(tag);
                const auto cursor = progress["document"].get<Xapian::docid>();
                if (cursor && posting != db.postlist_end(tag))
                    posting.skip_to(cursor + 1);
                std::vector<Xapian::docid> ids;
                while (posting != db.postlist_end(tag) && ids.size() < chunk_limit) {
                    ids.push_back(*posting);
                    ++posting;
                }
                const bool finished = posting == db.postlist_end(tag);
                for (auto id : ids) {
                    if (!current())
                        throw std::runtime_error("Candidate owner or project was removed");
                    auto document = db.get_document(id);
                    auto data = json::parse(document.get_data());
                    progress["document"] = id;
                    if (sources) {
                        if (data.value("generation", std::string()) != uid)
                            db.delete_document(id);
                    } else if (data.contains("text") && data.contains("count")) {
                        if (data.value("business_generation", std::string()) != uid) {
                            data["business_count"] = 0;
                            data["business_generation"] = uid;
                        }
                        write_candidate(db, indexer, str(data, "text"), data, epoch);
                    }
                }
                if (finished) {
                    if (sources) {
                        progress["stage"] = "candidate_prune";
                        progress["document"] = 0;
                    } else
                        done = true;
                }
            }
        }
        {
            ProjectGate gate(directory, true, false);
            if (!gate.locked()) {
                db.cancel_transaction();
                return false;
            }
            const auto latest = candidate_state(store);
            if (!current() || latest.is_null() || !latest.contains("job") ||
                latest["job"]["id"] != uid) {
                db.cancel_transaction();
                return false;
            }
            db.set_metadata("xs.candidate_progress", progress.dump());
            db.commit_transaction();
        }
    } catch (...) {
        try {
            db.cancel_transaction();
        } catch (...) {
        }
        throw;
    }
    report({{"job", uid}, {"progress", progress}, {"terms", handled}, {"done", done}});
    return true;
}
} // namespace xs
