#include "storage.hpp"
#include "scws_context.hpp"
#include "ipc.hpp"
#include <xapian.h>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <iomanip>
#include <sstream>
#include <iostream>
#include <set>
namespace xs {
namespace {
std::string value_encoding(const json &field, const json &value) {
    auto type = field["type"].get<std::string>();
    if (type == "integer") {
        std::uint64_t bits =
            static_cast<std::uint64_t>(value.get<std::int64_t>()) ^ (std::uint64_t(1) << 63);
        std::ostringstream s;
        s << std::hex << std::setfill('0') << std::setw(16) << bits;
        return s.str();
    }
    if (type == "float")
        return Xapian::sortable_serialise(value.get<double>());
    if (type == "boolean")
        return value.get<bool>() ? "1" : "0";
    return Xapian::Unicode::tolower(value.get<std::string>());
}
void index_document(Xapian::WritableDatabase &db, Xapian::TermGenerator &tg, const json &schema,
                    const json &payload, const std::string &database) {
    Xapian::Document doc;
    tg.set_document(doc);
    tg.set_termpos(0);
    json stored = json::object();
    for (const auto &field : schema["fields"]) {
        int slot = field["slot"].get<int>();
        auto key = std::to_string(slot);
        if (!payload["values"].contains(key))
            continue;
        const auto &value = payload["values"][key];
        auto type = field["type"].get<std::string>();
        auto p = prefix(slot);
        if (type == "text") {
            const auto text = value.get<std::string>();
            int weight = field["weight"].get<int>();
            tg.index_text(text, weight, p);
            tg.increase_termpos(100);
            if (field["search"].get<bool>()) {
                tg.index_text(text, weight);
                tg.increase_termpos(100);
            }
        } else {
            auto encoded = value_encoding(field, value);
            doc.add_value(slot, encoded);
            // Reserve a separator for exact terms; native numeric encodings can contain uppercase
            // bytes.
            doc.add_boolean_term(p + ":" + encoded);
            doc.add_boolean_term(p + "!");
        }
        if (field["stored"].get<bool>())
            stored[key] = value;
    }
    const auto id = payload["id"].get<std::string>();
    doc.add_boolean_term("Q" + id);
    doc.set_data(json({{"id", id}, {"database", database}, {"values", stored}}).dump());
    db.replace_document("Q" + id, doc);
}
struct IndexView {
    std::vector<Xapian::Database> indexes;
    std::vector<std::string> names;
    Xapian::Database combined;
    IndexView(const fs::path &root, const std::string &project, const json &states) {
        for (const auto &state : states) {
            auto name = state["name"].get<std::string>();
            auto path = database_path(root, project, name, state["active_generation"].get<int>());
            if (!fs::exists(path / "iamglass")) {
                if (state["role"] == "archive")
                    throw Error(503, "project_index_unavailable",
                                "A project index component is unavailable");
                continue;
            }
            indexes.emplace_back(path.string());
            names.push_back(name);
            combined.add_database(indexes.back());
        }
    }
};
class ProjectMatchDecider : public Xapian::MatchDecider {
    const IndexView &view_;

  public:
    explicit ProjectMatchDecider(const IndexView &view) : view_(view) {}
    bool operator()(const Xapian::Document &doc) const override {
        auto data = json::parse(doc.get_data());
        auto source = data.at("database").get<std::string>();
        auto id = data.at("id").get<std::string>();
        for (std::size_t i = 0; i < view_.names.size(); ++i) {
            if (view_.names[i] == source)
                return true;
            if (view_.indexes[i].term_exists("Q" + id))
                return false;
        }
        throw Error(503, "project_index_unavailable", "Unrecognized project index provenance");
    }
};
json stored_fields(const json &data, const json &schema) {
    json fields = json::object();
    for (const auto &field : schema["fields"]) {
        auto slot = std::to_string(field["slot"].get<int>());
        if (data["values"].contains(slot))
            fields[field["name"].get<std::string>()] = data["values"][slot];
    }
    return fields;
}
} // namespace
int run_importer(const fs::path &root, const std::string &project, const std::string &name,
                 std::int64_t epoch) {
    valid_name(project);
    valid_name(name);
    auto parent = root / "projects" / project / name;
    fs::create_directories(parent);
    int lock = open((parent / "import.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0)
        throw std::runtime_error("Cannot open importer lock");
    if (flock(lock, LOCK_EX | LOCK_NB) != 0) {
        close(lock);
        return 0;
    }
    try {
        Store store(root, false, true);
        Xapian::TermGenerator indexer;
        configure_scws2(indexer);
        // Bound each process run so a busy database cannot permanently occupy an importer slot.
        for (int batch = 0; batch < 8; ++batch) {
            json jobs = json::array();
            {
                auto s = store.sql("SELECT id,generation,kind,payload,schema FROM queue WHERE "
                                   "project=? AND db=? ORDER BY id LIMIT 64");
                s.bind(1, project).bind(2, name);
                std::size_t bytes = 0;
                while (s.step()) {
                    auto payload = s.text(3), schema = s.text(4);
                    bytes += payload.size() + schema.size();
                    jobs.push_back({{"id", s.number(0)},
                                    {"generation", s.number(1)},
                                    {"kind", s.text(2)},
                                    {"payload", json::parse(payload)},
                                    {"schema", json::parse(schema)}});
                    if (bytes >= 2 * 1024 * 1024)
                        break;
                }
            }
            if (jobs.empty())
                break;
            int generation = jobs[0]["generation"].get<int>();
            auto kind = jobs[0]["kind"].get<std::string>();
            auto id = jobs[0]["id"].get<std::int64_t>();
            if (kind == "publish" || kind == "cancel") {
                // The control job is ordered after all prior changes for this database.
                report_import(root, project, name, kind, id, epoch);
                continue;
            }
            auto path = database_path(root, project, name, generation);
            fs::create_directories(path);
            Xapian::WritableDatabase db(path.string(), Xapian::DB_CREATE_OR_OPEN);
            auto marker = db.get_metadata("xs.applied");
            std::int64_t applied = marker.empty() ? 0 : std::stoll(marker);
            std::int64_t last = applied;
            db.begin_transaction();
            for (const auto &job : jobs) {
                auto k = job["kind"].get<std::string>();
                if (job["generation"].get<int>() != generation || k == "publish" || k == "cancel")
                    break;
                auto seq = job["id"].get<std::int64_t>();
                if (seq > applied) {
                    if (k == "upsert") {
                        for (const auto &document : job["payload"])
                            index_document(db, indexer, job["schema"], document, name);
                    } else if (k == "delete") {
                        const auto id = job["payload"]["id"].get<std::string>();
                        Xapian::Document tombstone;
                        tombstone.add_boolean_term("Q" + id);
                        tombstone.add_boolean_term("XSDELETED");
                        tombstone.set_data(json({{"id", id},
                                                 {"database", name},
                                                 {"deleted", true},
                                                 {"values", json::object()}})
                                               .dump());
                        db.replace_document("Q" + id, tombstone);
                    } else if (k != "init")
                        throw std::runtime_error("Unknown queue operation");
                }
                last = std::max(last, seq);
            }
            db.set_metadata("xs.applied", std::to_string(last));
            db.commit_transaction();
            // Index commit and checkpoint are atomic; SQL acknowledgement can safely be retried.
            report_import(root, project, name, "applied", last, epoch);
        }
        close(lock);
        return 0;
    } catch (const Xapian::Error &e) {
        std::cerr << "importer xapian: " << e.get_description() << '\n';
        try {
            report_import(root, project, name, "failed", 0, epoch, e.get_description());
        } catch (...) {
        }
    } catch (const std::exception &e) {
        std::cerr << "importer: " << e.what() << '\n';
        try {
            report_import(root, project, name, "failed", 0, epoch, e.what());
        } catch (...) {
        }
    }
    close(lock);
    return 1;
}
json search(const fs::path &root, const std::string &project, const json &schema,
            const json &databases, const json &body) {
    keys(body, {"query", "limit", "offset", "filters", "sort"});
    std::string text = body.value("query", std::string());
    require(text.size() <= 4096, "query exceeds 4096 bytes");
    auto number = [&](const char *key, int def, int max) {
        if (!body.contains(key))
            return def;
        require(body[key].is_number_integer() && body[key] >= 0 && body[key] <= max,
                std::string(key) + " out of range");
        return body[key].get<int>();
    };
    int limit = number("limit", 10, 100), offset = number("offset", 0, 10000);
    IndexView view(root, project, databases);
    auto &combined = view.combined;
    Xapian::QueryParser qp;
    configure_scws2(qp);
    qp.set_database(combined);
    qp.set_default_op(Xapian::Query::OP_AND);
    for (const auto &f : schema["fields"]) {
        auto name = f["name"].get<std::string>();
        int slot = f["slot"].get<int>();
        if (f["type"] == "text")
            qp.add_prefix(name, prefix(slot));
    }
    // MatchAll is a static ref-counted object, and its copies are not thread-safe.
    Xapian::Query query = text.empty() ? Xapian::Query(std::string_view()) : qp.parse_query(text);
    auto field_by_name = [&](const std::string &name) -> json {
        for (const auto &f : schema["fields"])
            if (f["name"] == name)
                return f;
        throw Error(400, "unknown_field", "Unknown field: " + name);
    };
    if (body.contains("filters")) {
        require(body["filters"].is_array() && body["filters"].size() <= 32,
                "filters must be an array of at most 32 filters");
        for (const auto &filter : body["filters"]) {
            keys(filter, {"field", "value", "from", "to"});
            auto name = str(filter, "field");
            auto field = field_by_name(name);
            int slot = field["slot"].get<int>();
            require(field["type"] != "text", "Structured filtering requires a non-text field");
            auto encode = [&](const json &value) {
                auto checked = encode_document("filter", json{{name, value}}, schema);
                require(checked["values"].contains(std::to_string(slot)),
                        "Filter value must not be null");
                return value_encoding(field, value);
            };
            Xapian::Query condition;
            if (filter.contains("value")) {
                require(!filter.contains("from") && !filter.contains("to"),
                        "Cannot combine value and range");
                auto value = encode(filter["value"]);
                condition = Xapian::Query(prefix(slot) + ":" + value);
            } else {
                require(filter.contains("from") || filter.contains("to"),
                        "Filter needs value or range");
                if (filter.contains("from") && filter.contains("to"))
                    condition = Xapian::Query(Xapian::Query::OP_VALUE_RANGE, slot,
                                              encode(filter["from"]), encode(filter["to"]));
                else if (filter.contains("from"))
                    condition =
                        Xapian::Query(Xapian::Query::OP_VALUE_GE, slot, encode(filter["from"]));
                else
                    condition =
                        Xapian::Query(Xapian::Query::OP_VALUE_LE, slot, encode(filter["to"]));
            }
            condition =
                Xapian::Query(Xapian::Query::OP_AND, condition, Xapian::Query(prefix(slot) + "!"));
            query = Xapian::Query(Xapian::Query::OP_FILTER, query, condition);
        }
    }
    Xapian::Enquire enquire(combined);
    enquire.set_query(query);
    if (body.contains("sort")) {
        keys(body["sort"], {"field", "order"});
        auto field = field_by_name(str(body["sort"], "field"));
        require(field["type"] != "text", "Text sorting is not available in this iteration");
        auto order = body["sort"].value("order", std::string("asc"));
        require(order == "asc" || order == "desc", "sort.order must be asc or desc");
        enquire.set_sort_by_value_then_relevance(field["slot"].get<int>(), order == "desc");
    }
    query = Xapian::Query(Xapian::Query::OP_AND_NOT, query, Xapian::Query("XSDELETED"));
    enquire.set_query(query);
    ProjectMatchDecider decider(view);
    auto matches =
        enquire.get_mset(offset, limit, 0, nullptr, view.indexes.size() > 1 ? &decider : nullptr);
    json hits = json::array();
    std::size_t bytes = 0;
    for (auto it = matches.begin(); it != matches.end(); ++it) {
        auto data = json::parse(it.get_document().get_data());
        json hit = {{"id", data["id"]},
                    {"weight", it.get_weight()},
                    {"fields", stored_fields(data, schema)}};
        bytes += hit.dump().size();
        if (bytes > 4 * 1024 * 1024)
            throw Error(413, "result_too_large", "Result exceeds 4 MiB; reduce limit");
        hits.push_back(std::move(hit));
    }
    return {{"hits", hits},
            {"total",
             {{"estimated", matches.get_matches_estimated()},
              {"lower_bound", matches.get_matches_lower_bound()},
              {"upper_bound", matches.get_matches_upper_bound()}}},
            {"offset", offset},
            {"limit", limit}};
}
json read_document(const fs::path &root, const std::string &project, const json &schema,
                   const json &states, const std::string &id) {
    IndexView view(root, project, states);
    for (auto &index : view.indexes) {
        auto it = index.postlist_begin("Q" + id);
        if (it == index.postlist_end("Q" + id))
            continue;
        auto data = json::parse(index.get_document(*it).get_data());
        if (data.value("deleted", false))
            break;
        return {{"id", id}, {"fields", stored_fields(data, schema)}};
    }
    throw Error(404, "document_not_found", "Document not found");
}
} // namespace xs
