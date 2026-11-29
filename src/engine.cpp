#include "storage.hpp"
#include "scws_context.hpp"
#include "ipc.hpp"
#include "fields.hpp"
#include <xapian.h>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <iomanip>
#include <sstream>
#include <iostream>
#include <set>
#include <map>
#include <cctype>
namespace xs {
namespace {
std::string value_encoding(const Field &field, const json &value) {
    // A fixed presence byte makes the empty string distinct from an absent value.
    return std::string(1, '\x01') + (field.numeric()
                                         ? Xapian::sortable_serialise(value.get<double>())
                                         : value.get<std::string>());
}
void index_text(Xapian::Document &doc, Xapian::TermGenerator &tg, const Field &field,
                const std::string &text, const std::string &term_prefix) {
    if (field.tokenizer.kind == TokenKind::Default) {
        if (field.index_pos)
            tg.index_text(text, field.weight, term_prefix);
        else
            tg.index_text_without_positions(text, field.weight, term_prefix);
    } else {
        for (const auto &token : tokenize(field.tokenizer, text)) {
            auto term = term_prefix + Xapian::Unicode::tolower(token);
            if (field.index_pos) {
                tg.increase_termpos(1);
                doc.add_posting(term, tg.get_termpos(), field.weight);
            } else
                doc.add_term(term, field.weight);
        }
    }
    tg.increase_termpos(100);
}
void index_document(Xapian::WritableDatabase &db, Xapian::TermGenerator &tg, const json &schema,
                    const json &payload, const std::string &database) {
    const auto plan = field_plan(schema);
    Xapian::Document doc;
    tg.set_document(doc);
    tg.set_termpos(0);
    json stored = json::object();
    auto route = [&](const Field &f, const std::string &text) {
        if (f.self())
            index_text(doc, tg, f, text, prefix(f.vno));
        if (f.mixed())
            index_text(doc, tg, f, text, "");
    };
    for (const auto &f : plan->fields) {
        auto key = std::to_string(f.vno);
        if (payload["values"].contains(key)) {
            const auto &value = payload["values"][key];
            if (f.primary())
                doc.add_boolean_term(key_term(value.get<std::string>()));
            else if (!f.numeric() && (f.self() || f.mixed()))
                route(f, value.get<std::string>());
            if (f.sortable) {
                doc.add_value(f.vno, value_encoding(f, value));
                doc.add_boolean_term(presence_term(f.vno));
            }
            stored[key] = value;
        }
        if (payload.contains("extra") && payload["extra"].contains(key)) {
            const auto &extra = payload["extra"][key];
            for (const auto &item : extra["terms"]) {
                const auto term = Xapian::Unicode::tolower(item["term"].get<std::string>());
                auto weight = f.weight * item["weight"].get<unsigned>();
                if (f.self())
                    doc.add_term(prefix(f.vno) + term, weight);
                if (f.mixed())
                    doc.add_term(term, weight);
            }
            for (const auto &text : extra["texts"])
                route(f, text.get<std::string>());
        }
    }
    const auto id = payload["id"].get<std::string>();
    doc.set_data(json({{"id", id}, {"database", database}, {"values", stored}}).dump());
    db.replace_document(key_term(id), doc);
}
class TokenFieldProcessor : public Xapian::FieldProcessor {
    Field field_;
    std::shared_ptr<const std::map<std::string, std::string>> raw_;

  public:
    explicit TokenFieldProcessor(const Field &field,
                                 std::shared_ptr<const std::map<std::string, std::string>> raw)
        : field_(field), raw_(std::move(raw)) {}
    Xapian::Query operator()(const std::string &argument) override {
        auto found = raw_->find(argument);
        const auto &text = found == raw_->end() ? argument : found->second;
        require(field_.self(), "Field is not indexed for field queries: " + field_.name);
        if (field_.primary()) {
            valid_id(text);
            return Xapian::Query(0.0, Xapian::Query(key_term(text)));
        }
        std::vector<Xapian::Query> terms;
        for (const auto &term : tokenize(field_.tokenizer, text))
            terms.emplace_back(prefix(field_.vno) + Xapian::Unicode::tolower(term));
        Xapian::Query result(Xapian::Query::OP_AND, terms.begin(), terms.end());
        return field_.weight ? result : Xapian::Query(0.0, result);
    }
};
std::string query_alias(unsigned vno) {
    std::string result = "xsfield";
    do {
        result += static_cast<char>('a' + vno % 26);
        vno /= 26;
    } while (vno);
    return result;
}
struct QueryInput {
    std::string text;
    std::shared_ptr<std::map<std::string, std::string>> raw =
        std::make_shared<std::map<std::string, std::string>>();
};
QueryInput prepare_query(const std::string &source, const FieldPlan &plan, bool custom_mixed) {
    QueryInput out;
    auto marker = [&](const std::string &value) {
        unsigned n = out.raw->size();
        std::string key = "xsraw";
        do {
            key += static_cast<char>('a' + n % 26);
            n /= 26;
        } while (n);
        out.raw->emplace(key, value);
        return key;
    };
    auto space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    auto literal = [&](std::size_t &i) {
        std::string value;
        if (source[i] == '"') {
            ++i;
            bool closed = false;
            while (i < source.size()) {
                char c = source[i++];
                if (c == '"') {
                    closed = true;
                    break;
                }
                if (c == '\\' && i < source.size())
                    c = source[i++];
                value += c;
            }
            require(closed, "Unclosed query quote");
        } else {
            auto begin = i;
            while (i < source.size() && !space(source[i]) && source[i] != '(' && source[i] != ')')
                ++i;
            value = source.substr(begin, i - begin);
        }
        return value;
    };
    const Field *scope = nullptr;
    std::vector<const Field *> scopes;
    for (std::size_t i = 0; i < source.size();) {
        char c = source[i];
        if (space(c) || c == '+' || c == '-' || c == '~') {
            out.text += c;
            ++i;
            continue;
        }
        if (c == '(') {
            scopes.push_back(scope);
            out.text += c;
            ++i;
            continue;
        }
        if (c == ')') {
            if (!scopes.empty()) {
                scope = scopes.back();
                scopes.pop_back();
            }
            out.text += c;
            ++i;
            continue;
        }
        if (c == '"') {
            auto begin = i;
            auto value = literal(i);
            if (scope && scope->tokenizer.kind != TokenKind::Default)
                out.text += marker(value);
            else
                out.text += source.substr(begin, i - begin);
            continue;
        }
        auto begin = i;
        auto probe = i;
        while (probe < source.size() && !space(source[probe]) && source[probe] != ':' &&
               source[probe] != '(' && source[probe] != ')' && source[probe] != '"')
            ++probe;
        if (probe < source.size() && source[probe] == ':') {
            const auto &field = plan.at(source.substr(i, probe - i));
            require(field.self(), "Field is not indexed for field queries: " + field.name);
            out.text += query_alias(field.vno) + ":";
            i = probe + 1;
            require(i < source.size(), "Missing field query value");
            if (source[i] == '(') {
                scopes.push_back(scope);
                scope = &field;
                out.text += '(';
                ++i;
                continue;
            }
            auto start = i;
            auto value = literal(i);
            require(!value.empty(), "Empty field query value");
            if (field.primary() || field.tokenizer.kind != TokenKind::Default)
                out.text += marker(value);
            else
                out.text += source.substr(start, i - start);
            continue;
        }
        auto value = literal(i);
        require(i > begin, "Unexpected query character");
        bool operation = value == "AND" || value == "OR" || value == "NOT" || value == "XOR" ||
                         value == "NEAR" || value == "ADJ" || value.compare(0, 5, "NEAR/") == 0 ||
                         value.compare(0, 4, "ADJ/") == 0;
        if (!operation &&
            ((scope && scope->tokenizer.kind != TokenKind::Default) || (!scope && custom_mixed)))
            out.text += marker(value);
        else
            out.text += value;
    }
    return out;
}
class MixedProcessor : public Xapian::FieldProcessor {
    std::shared_ptr<const FieldPlan> plan_;
    std::shared_ptr<const std::map<std::string, std::string>> raw_;
    const Xapian::Database &database_;

  public:
    MixedProcessor(std::shared_ptr<const FieldPlan> plan,
                   std::shared_ptr<const std::map<std::string, std::string>> raw,
                   const Xapian::Database &database)
        : plan_(std::move(plan)), raw_(std::move(raw)), database_(database) {}
    Xapian::Query operator()(const std::string &name) override {
        auto found = raw_->find(name);
        if (found == raw_->end())
            return Xapian::Query(name);
        std::vector<Xapian::Query> alternatives;
        std::set<std::string> seen;
        std::set<std::string> query_shapes;
        for (const auto &field : plan_->fields)
            if (field.mixed() && seen.insert(field.tokenizer.canonical).second) {
                if (field.tokenizer.kind == TokenKind::Default) {
                    Xapian::QueryParser parser;
                    configure_scws2(parser);
                    parser.set_database(database_);
                    parser.set_default_op(Xapian::Query::OP_AND);
                    auto candidate = parser.parse_query(found->second, 0);
                    if (query_shapes.insert(candidate.get_description()).second)
                        alternatives.push_back(std::move(candidate));
                } else {
                    std::vector<std::string> tokens;
                    try {
                        tokens = tokenize(field.tokenizer, found->second);
                    } catch (const Error &) {
                        continue;
                    } // This rule cannot represent the input; other mixed rules still apply.
                    std::vector<Xapian::Query> terms;
                    for (const auto &term : tokens)
                        terms.emplace_back(Xapian::Unicode::tolower(term));
                    Xapian::Query candidate(Xapian::Query::OP_AND, terms.begin(), terms.end());
                    if (query_shapes.insert(candidate.get_description()).second)
                        alternatives.push_back(std::move(candidate));
                }
            }
        return Xapian::Query(Xapian::Query::OP_OR, alternatives.begin(), alternatives.end());
    }
};
void check_positions(const Xapian::Query &query, const FieldPlan &plan) {
    auto type = query.get_type();
    if (type == Xapian::Query::OP_PHRASE || type == Xapian::Query::OP_NEAR) {
        for (auto t = query.get_terms_begin(); t != query.get_terms_end(); ++t) {
            auto term = *t;
            bool matched = false;
            for (const auto &f : plan.fields)
                if (term.compare(0, prefix(f.vno).size(), prefix(f.vno)) == 0) {
                    require(f.index_pos, "Position queries require index_pos=true: " + f.name);
                    matched = true;
                    break;
                }
            if (!matched) {
                bool enabled = false;
                for (const auto &f : plan.fields)
                    if (f.mixed() && f.index_pos)
                        enabled = true;
                require(
                    enabled,
                    "Default position queries require an indexed mixed field with index_pos=true");
            }
        }
    }
    for (unsigned i = 0; i < query.get_num_subqueries(); ++i)
        check_positions(query.get_subquery(i), plan);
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
            if (view_.indexes[i].term_exists(key_term(id)))
                return false;
        }
        throw Error(503, "project_index_unavailable", "Unrecognized project index provenance");
    }
};
json stored_fields(const json &data, const json &schema) {
    json fields = json::object();
    for (const auto &field : schema["fields"]) {
        auto slot = std::to_string(field["vno"].get<int>());
        if (data["values"].contains(slot))
            fields[field["name"].get<std::string>()] = data["values"][slot];
    }
    return fields;
}
} // namespace
int run_importer(const fs::path &root, const std::string &project, const std::string &name,
                 std::int64_t epoch, const std::string &identity, int owner,
                 const std::string &writer_nonce) {
    valid_name(project);
    valid_name(name);
    if (getppid() != owner)
        return 0;
    const auto project_path = project_directory(root, project);
    if (!fs::exists(project_path / "metadata.sqlite3"))
        return 0;
    ProjectDirectory directory(project_path);
    {
        Store initial(project_path, false, true);
        if (initial.identity() != identity)
            return 0;
    }
    // This single-threaded child stays anchored to the opened project inode.
    // Relative writes cannot recreate a removed project or enter a same-name replacement.
    directory.enter();
    auto parent = fs::path(name);
    if (!directory.current())
        return 0;
    fs::create_directory(parent);
    int lock =
        open((parent / "import.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0)
        throw std::runtime_error("Cannot open importer lock");
    if (flock(lock, LOCK_EX | LOCK_NB) != 0) {
        close(lock);
        return 0;
    }
    try {
        Store store(".", false, true);
        report_import(root, project, name, "claim", 0, epoch, identity, writer_nonce);
        auto current = [&] {
            if (getppid() != owner || !directory.current() || store.identity() != identity)
                return false;
            const auto state = store.database(project, name);
            return state["retry_epoch"] == epoch && state["writer_nonce"] == writer_nonce &&
                   state["error"] == "" && state["role"] != "retired";
        };
        if (!current()) {
            close(lock);
            return 0;
        }
        Xapian::TermGenerator indexer;
        configure_scws2(indexer);
        // Bound each process run so a busy database cannot permanently occupy an importer slot.
        for (int batch = 0; batch < 8; ++batch) {
            if (!current()) {
                close(lock);
                return 0;
            }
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
                report_import(root, project, name, kind, id, epoch, identity, writer_nonce);
                continue;
            }
            auto path = parent / ("g" + std::to_string(generation));
            if (!current()) {
                close(lock);
                return 0;
            }
            const auto reader = "reader." + name + ".g" + std::to_string(generation) + ".lock";
            if (!fs::exists(reader))
                directory.touch(reader);
            fs::create_directory(path);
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
                        for (const auto &document : job["payload"]) {
                            if (getppid() != owner || !directory.current()) {
                                close(lock);
                                return 0;
                            }
                            index_document(db, indexer, job["schema"], document, name);
                        }
                    } else if (k == "delete") {
                        const auto id = job["payload"]["id"].get<std::string>();
                        Xapian::Document tombstone;
                        tombstone.add_boolean_term(key_term(id));
                        tombstone.add_boolean_term("\x02T");
                        tombstone.set_data(json({{"id", id},
                                                 {"database", name},
                                                 {"deleted", true},
                                                 {"values", json::object()}})
                                               .dump());
                        db.replace_document(key_term(id), tombstone);
                    } else if (k != "init")
                        throw std::runtime_error("Unknown queue operation");
                }
                last = std::max(last, seq);
            }
            if (!current()) {
                close(lock);
                return 0;
            }
            db.set_metadata("xs.applied", std::to_string(last));
            db.commit_transaction();
            // Index commit and checkpoint are atomic; SQL acknowledgement can safely be retried.
            report_import(root, project, name, "applied", last, epoch, identity, writer_nonce);
        }
        close(lock);
        return 0;
    } catch (const Xapian::Error &e) {
        std::cerr << "importer xapian: " << e.get_description() << '\n';
        try {
            report_import(root, project, name, "failed", 0, epoch, identity, writer_nonce,
                          e.get_description());
        } catch (...) {
        }
    } catch (const std::exception &e) {
        std::cerr << "importer: " << e.what() << '\n';
        try {
            report_import(root, project, name, "failed", 0, epoch, identity, writer_nonce,
                          e.what());
        } catch (...) {
        }
    }
    close(lock);
    return 1;
}
int prepare_reset(const fs::path &root, const std::string &project, const std::string &identity,
                  int generation, std::int64_t sequence, int owner) {
    if (getppid() != owner)
        return 1;
    ProjectDirectory directory(project_directory(root, project));
    directory.enter();
    Store store(".", false, true);
    require(store.identity() == identity, "Project instance changed");
    auto primary = store.primary(project);
    require(primary["next_generation"] == generation && primary["accepted"] == sequence,
            "Reset preparation state changed");
    const auto name = primary["name"].get<std::string>();
    fs::create_directory(name);
    int lock = open((fs::path(name) / "import.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) < 0) {
        if (lock >= 0)
            close(lock);
        throw std::runtime_error("Index writer is still active");
    }
    try {
        Xapian::Database source;
        for (const auto &index : store.search_indexes(project)) {
            auto path = fs::path(index["name"].get<std::string>()) /
                        ("g" + std::to_string(index["active_generation"].get<int>()));
            if (fs::exists(path / "iamglass"))
                source.add_database(Xapian::Database(path.string()));
        }
        const auto path = fs::path(name) / ("g" + std::to_string(generation));
        if (getppid() != owner || !directory.current())
            throw std::runtime_error("Project was removed");
        fs::create_directory(path);
        {
            Xapian::WritableDatabase target(path.string(), Xapian::DB_CREATE_OR_OVERWRITE);
            for (auto key = source.synonym_keys_begin(); key != source.synonym_keys_end(); ++key) {
                std::size_t copied = 0;
                for (auto term = source.synonyms_begin(*key); term != source.synonyms_end(*key);
                     ++term) {
                    if (++copied % 64 == 0 && (getppid() != owner || !directory.current()))
                        throw std::runtime_error("Reset owner or project was removed");
                    target.add_synonym(*key, *term);
                }
                if (getppid() != owner || !directory.current())
                    throw std::runtime_error("Project was removed");
            }
            if (getppid() != owner || !directory.current())
                throw std::runtime_error("Project was removed");
            target.set_metadata("xs.applied", std::to_string(sequence));
            target.commit();
        }
        directory.touch("reader." + name + ".g" + std::to_string(generation) + ".lock");
        int parent = open(name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (parent < 0)
            throw std::runtime_error("Cannot open reset parent");
        int result = fsync(parent);
        close(parent);
        if (result < 0)
            throw std::runtime_error("Cannot sync reset parent");
        close(lock);
        return getppid() == owner && directory.current() ? 0 : 1;
    } catch (...) {
        close(lock);
        throw;
    }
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
    auto plan = field_plan(schema);
    bool custom_mixed = false;
    for (const auto &field : plan->fields)
        if (field.mixed() && field.tokenizer.kind != TokenKind::Default)
            custom_mixed = true;
    auto input = prepare_query(text, *plan, custom_mixed);
    for (const auto &f : plan->fields) {
        if (f.self() && !f.primary() && f.tokenizer.kind == TokenKind::Default)
            qp.add_prefix(query_alias(f.vno), prefix(f.vno));
        else
            qp.add_prefix(query_alias(f.vno), (new TokenFieldProcessor(f, input.raw))->release());
    }
    if (custom_mixed)
        qp.add_prefix("", (new MixedProcessor(plan, input.raw, combined))->release());
    Xapian::Query query =
        text.empty() ? Xapian::Query(std::string_view()) : qp.parse_query(input.text);
    check_positions(query, *plan);
    if (body.contains("filters")) {
        require(body["filters"].is_array() && body["filters"].size() <= 32,
                "filters must contain at most 32 conditions");
        for (const auto &filter : body["filters"]) {
            keys(filter, {"field", "term", "value", "from", "to"});
            const auto &f = plan->at(str(filter, "field"));
            Xapian::Query condition;
            if (filter.contains("term")) {
                require(!filter.contains("value") && !filter.contains("from") &&
                            !filter.contains("to"),
                        "Cannot combine term with value/range");
                require(f.self(), "term filtering requires index_field=true");
                auto term = str(filter, "term");
                valid_literal_term(term);
                condition = Xapian::Query(
                    f.primary() ? key_term(term) : prefix(f.vno) + Xapian::Unicode::tolower(term));
            } else {
                require(f.sortable, "Value filtering requires sortable=true: " + f.name);
                auto encode = [&](const json &value) {
                    auto checked = encode_fields(json{{f.name, value}}, schema);
                    require(checked.contains(std::to_string(f.vno)),
                            "Filter value must not be null");
                    return value_encoding(f, value);
                };
                if (filter.contains("value")) {
                    require(!filter.contains("from") && !filter.contains("to"),
                            "Cannot combine value and range");
                    auto value = encode(filter["value"]);
                    condition = Xapian::Query(Xapian::Query::OP_VALUE_RANGE, f.vno, value, value);
                } else {
                    require(filter.contains("from") || filter.contains("to"),
                            "Filter requires term, value or range");
                    if (filter.contains("from") && filter.contains("to"))
                        condition = Xapian::Query(Xapian::Query::OP_VALUE_RANGE, f.vno,
                                                  encode(filter["from"]), encode(filter["to"]));
                    else if (filter.contains("from"))
                        condition = Xapian::Query(Xapian::Query::OP_VALUE_GE, f.vno,
                                                  encode(filter["from"]));
                    else
                        condition =
                            Xapian::Query(Xapian::Query::OP_VALUE_LE, f.vno, encode(filter["to"]));
                }
                condition = Xapian::Query(Xapian::Query::OP_AND, condition,
                                          Xapian::Query(presence_term(f.vno)));
            }
            query = Xapian::Query(Xapian::Query::OP_FILTER, query, condition);
        }
    }
    Xapian::Enquire enquire(combined);
    enquire.set_query(query);
    if (body.contains("sort")) {
        keys(body["sort"], {"field", "order"});
        const auto &field = plan->at(str(body["sort"], "field"));
        require(field.sortable, "Sorting requires sortable=true: " + field.name);
        auto order = body["sort"].value("order", std::string("asc"));
        require(order == "asc" || order == "desc", "sort.order must be asc or desc");
        enquire.set_sort_by_value_then_relevance(field.vno, order == "desc");
    }
    query = Xapian::Query(Xapian::Query::OP_AND_NOT, query, Xapian::Query("\x02T"));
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
        auto it = index.postlist_begin(key_term(id));
        if (it == index.postlist_end(key_term(id)))
            continue;
        auto data = json::parse(index.get_document(*it).get_data());
        if (data.value("deleted", false))
            break;
        return {{"id", id}, {"fields", stored_fields(data, schema)}};
    }
    throw Error(404, "document_not_found", "Document not found");
}
} // namespace xs
