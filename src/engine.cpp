#include "storage.hpp"
#include "scws_context.hpp"
#include "ipc.hpp"
#include "fields.hpp"
#include "document_index.hpp"
#include "index_storage.hpp"
#include "synonyms.hpp"
#include "dictionary.hpp"
#include "search_log.hpp"
#include "candidates.hpp"
#include "pinyin.hpp"
#include "facets.hpp"
#include "search_options.hpp"
#include "search_query.hpp"
#include "snippets.hpp"
#include "runtime.hpp"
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
#include <thread>
#include <condition_variable>
namespace xs {
namespace {
// Compaction can spend a long time inside one native table. Directory/owner loss
// stops the child even when Xapian has not reached its next progress callback.
class CompactOwnerWatch {
    std::mutex mutex_;
    std::condition_variable changed_;
    bool stop_ = false;
    std::thread thread_;

  public:
    CompactOwnerWatch(const ProjectDirectory &directory, int owner)
        : thread_([this, &directory, owner] {
              std::unique_lock<std::mutex> lock(mutex_);
              while (!changed_.wait_for(lock, std::chrono::milliseconds(100),
                                        [this] { return stop_; })) {
                  lock.unlock();
                  if (getppid() != owner || !directory.current())
                      _exit(0);
                  lock.lock();
              }
          }) {}
    ~CompactOwnerWatch() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        changed_.notify_all();
        thread_.join();
    }
};
class TokenFieldProcessor : public Xapian::FieldProcessor {
    Field field_;
    const Xapian::Database &database_;
    SynonymOptions options_;
    std::shared_ptr<const std::map<std::string, std::string>> raw_;

  public:
    explicit TokenFieldProcessor(const Field &field,
                                 std::shared_ptr<const std::map<std::string, std::string>> raw,
                                 const Xapian::Database &database, const SynonymOptions &options)
        : field_(field), database_(database), options_(options), raw_(std::move(raw)) {}
    Xapian::Query operator()(const std::string &argument) override {
        auto found = raw_->find(argument);
        const auto &text = found == raw_->end() ? argument : found->second;
        require(field_.self(), "Field is not indexed for field queries: " + field_.name);
        if (field_.primary()) {
            valid_id(text);
            return Xapian::Query(0.0, Xapian::Query(key_term(text)));
        }
        auto result = token_query(field_.tokenizer, text, prefix(field_.vno), database_, options_);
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
QueryInput prepare_query(const std::string &source, const FieldPlan &plan, bool custom_mixed,
                         std::shared_ptr<std::map<std::string, std::string>> raw = nullptr) {
    QueryInput out;
    if (raw)
        out.raw = std::move(raw);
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
    bool simple_operand = false, proximity_pending = false;
    std::vector<const Field *> scopes;
    for (std::size_t i = 0; i < source.size();) {
        char c = source[i];
        if (space(c) || c == '+' || c == '-' || c == '~') {
            require(space(c) || !proximity_pending, "NEAR/ADJ requires simple unquoted operands");
            if (!space(c))
                simple_operand = false;
            out.text += c;
            ++i;
            continue;
        }
        if (c == '(') {
            require(!proximity_pending, "NEAR/ADJ does not accept grouped operands");
            simple_operand = false;
            scopes.push_back(scope);
            out.text += c;
            ++i;
            continue;
        }
        if (c == ')') {
            require(!proximity_pending, "Missing NEAR/ADJ operand");
            simple_operand = false;
            if (!scopes.empty()) {
                scope = scopes.back();
                scopes.pop_back();
            }
            out.text += c;
            ++i;
            continue;
        }
        if (c == '"') {
            require(!proximity_pending, "NEAR/ADJ does not accept quoted operands");
            simple_operand = false;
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
                require(!proximity_pending, "NEAR/ADJ does not accept grouped operands");
                simple_operand = false;
                scopes.push_back(scope);
                scope = &field;
                out.text += '(';
                ++i;
                continue;
            }
            const bool quoted = source[i] == '"';
            require(!proximity_pending || !quoted, "NEAR/ADJ does not accept quoted operands");
            auto start = i;
            auto value = literal(i);
            require(!value.empty(), "Empty field query value");
            simple_operand = !quoted;
            proximity_pending = false;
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
        const bool proximity = value == "NEAR" || value == "ADJ" ||
                               value.compare(0, 5, "NEAR/") == 0 ||
                               value.compare(0, 4, "ADJ/") == 0;
        if (proximity) {
            require(simple_operand && !proximity_pending,
                    "NEAR/ADJ requires simple unquoted operands");
            const auto slash = value.find('/');
            if (slash != std::string::npos) {
                const auto width = value.substr(slash + 1);
                require(!width.empty() &&
                            width.find_first_not_of("0123456789") == std::string::npos &&
                            width.size() <= 6 && std::stoul(width) > 0,
                        "NEAR/ADJ distance must be an integer in 1..999999");
            }
            proximity_pending = true;
            simple_operand = false;
        } else if (operation) {
            require(!proximity_pending, "Missing NEAR/ADJ operand");
            simple_operand = false;
        } else {
            proximity_pending = false;
            simple_operand = true;
        }
        if (!operation &&
            ((scope && scope->tokenizer.kind != TokenKind::Default) || (!scope && custom_mixed)))
            out.text += marker(value);
        else
            out.text += value;
    }
    require(!proximity_pending, "Missing NEAR/ADJ operand");
    return out;
}
class MixedProcessor : public Xapian::FieldProcessor {
    std::shared_ptr<const FieldPlan> plan_;
    std::shared_ptr<const std::map<std::string, std::string>> raw_;
    const Xapian::Database &database_;
    SynonymOptions options_;
    std::string dictionary_;

  public:
    MixedProcessor(std::shared_ptr<const FieldPlan> plan,
                   std::shared_ptr<const std::map<std::string, std::string>> raw,
                   const Xapian::Database &database, const SynonymOptions &options,
                   const std::string &dictionary)
        : plan_(std::move(plan)), raw_(std::move(raw)), database_(database), options_(options),
          dictionary_(dictionary) {}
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
                    configure_scws2(parser, dictionary_);
                    parser.set_database(database_);
                    parser.set_default_op(Xapian::Query::OP_AND);
                    options_.configure(parser);
                    auto candidate = parser.parse_query(found->second, options_.flags(0));
                    if (query_shapes.insert(candidate.get_description()).second)
                        alternatives.push_back(std::move(candidate));
                } else {
                    Xapian::Query candidate;
                    try {
                        candidate =
                            token_query(field.tokenizer, found->second, "", database_, options_);
                    } catch (const Error &) {
                        continue;
                    } // This rule cannot represent the input; other mixed rules still apply.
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
            if (const auto *field = plan.term_field(*t))
                require(field->index_pos,
                        "Position queries require index_pos=true: " + field->name);
            else {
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
// Snapshot a small posting-list chunk before mutating the writable database.
// Reopening the iterator sees the remaining uncommitted postings without
// retaining every matching document ID or a stale iterator across deletions.
void erase_matching(Xapian::WritableDatabase &database, const std::string &term,
                    CandidateChanges &changes, const std::function<bool()> &current) {
    for (;;) {
        if (!current())
            throw std::runtime_error("Index owner or project was removed");
        std::vector<Xapian::docid> ids;
        {
            auto posting = database.postlist_begin(term);
            while (posting != database.postlist_end(term) && ids.size() < 512) {
                ids.push_back(*posting);
                ++posting;
            }
        }
        for (auto id : ids) {
            if (!current())
                throw std::runtime_error("Index owner or project was removed");
            if (changes.enabled && !changes.full)
                changes.capture(database.get_document(id));
            database.delete_document(id);
        }
        if (ids.size() < 512)
            break;
    }
}
struct IndexView {
    std::vector<Xapian::Database> indexes;
    Xapian::Database combined;
    IndexView(const fs::path &root, const std::string &project, const json &states) {
        ProjectDirectory directory(project_directory(root, project));
        ProjectGate gate(directory, false);
        for (const auto &state : states) {
            const auto name = state["name"].get<std::string>();
            if (pending_write(project_directory(root, project), state))
                throw Error(503, "index_recovering", "Index write recovery is pending");
            for (const auto &component : online_components(state)) {
                const auto path = locate_index(project_directory(root, project), component);
                indexes.emplace_back(path.string());
                combined.add_database(indexes.back());
            }
        }
    }
};
json index_metrics(const Xapian::Database &database, const fs::path &path) {
    std::int64_t bytes = 0;
    for (const auto &item : fs::directory_iterator(path))
        if (item.is_regular_file() && !item.is_symlink())
            bytes += item.file_size();
    return {{"documents", database.get_doccount()}, {"bytes", bytes}};
}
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
                 const std::string &writer_nonce, bool archive_requested, int log_retention_days,
                 bool candidates_allowed) {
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
    if (!directory.current())
        return 0;
    int lock =
        open((name + ".import.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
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
        auto batch_started_us = monotonic_us();
        auto rpc = [&](const std::string &type, std::int64_t sequence,
                       json extra = json::object()) {
            if (type == "applied")
                extra["batch_elapsed_ms"] = (monotonic_us() - batch_started_us) / 1000.0;
            extra.update({{"type", type},
                          {"project", project},
                          {"database", name},
                          {"sequence", sequence},
                          {"epoch", epoch},
                          {"identity", identity},
                          {"writer_nonce", writer_nonce}});
            auto result = coordinator_call(root, extra);
            if (result.value("status", 500) != 200 || result.value("obsolete", false))
                throw std::runtime_error("Index actor became obsolete");
            return result;
        };
        auto publish = [&](const json &plan) {
            {
                ProjectGate gate(directory, true);
                move_publication(directory, ".", plan, current);
            }
            rpc("publish", plan["sequence"].get<std::int64_t>(), {{"publication", plan["id"]}});
        };
        Xapian::TermGenerator indexer;
        configure_scws2(indexer);
        std::string loaded_dictionary;
        // Bound each run so a busy library cannot monopolize an importer slot.
        for (int batch = 0; batch < 8 && current(); ++batch) {
            batch_started_us = monotonic_us();
            auto state = store.database(project, name);
            if (state["layout"].contains("publication")) {
                publish(state["layout"]["publication"]);
                continue;
            }
            if (archive_requested && state["mode"] == "normal") {
                auto started = rpc("begin_archive", 0);
                archive_requested = false;
                if (!started.value("skipped", false))
                    state = store.database(project, name);
            }
            if (state["mode"] == "archiving") {
                const auto job = state["layout"]["archive_job"];
                const auto output = prepared_path(str(job, "archive"));
                bool ready = false;
                try {
                    if (index_identity(output) == job["archive"])
                        ready =
                            Xapian::Database(output.string()).get_metadata("xs.compact_ready") ==
                            "1";
                } catch (const Xapian::Error &) {
                }
                if (!ready) {
                    if (!current())
                        break;
                    fs::remove_all(output);
                    Xapian::Database source;
                    for (const auto &component : online_components(state))
                        source.add_database(
                            Xapian::Database(locate_index(".", component).string()));
                    class CheckedCompactor : public Xapian::Compactor {
                        std::function<bool()> current_;

                      public:
                        explicit CheckedCompactor(std::function<bool()> check)
                            : current_(std::move(check)) {}
                        void set_status(const std::string &, const std::string &) override {
                            if (!current_())
                                throw std::runtime_error("Archive owner or project was removed");
                        }
                    } compactor(current);
                    {
                        CompactOwnerWatch watch(directory, owner);
                        source.compact(output.string(), 0, 0, compactor);
                    }
                    if (!current())
                        break;
                    {
                        Xapian::WritableDatabase target(output.string(), Xapian::DB_OPEN);
                        target.set_metadata("xs.index_id", str(job, "archive"));
                        target.set_metadata("xs.generation",
                                            std::to_string(job["generation"].get<int>()));
                        target.set_metadata("xs.applied",
                                            std::to_string(job["sequence"].get<std::int64_t>()));
                        target.set_metadata("xs.compact_ready", "1");
                        target.commit();
                    }
                    sync_index_directory(".");
                }
                create_index(prepared_path(str(job, "delta")), str(job, "delta"),
                             job["generation"].get<int>(), job["sequence"].get<std::int64_t>());
                auto prepared = rpc("prepare_archive", job["sequence"].get<std::int64_t>());
                publish(prepared.at("publication"));
                continue;
            }
            json jobs = json::array();
            {
                auto s = store.sql("SELECT id,generation,kind,payload,schema FROM queue WHERE "
                                   "project=? AND db=? ORDER BY id LIMIT 64");
                s.bind(1, project).bind(2, name);
                std::size_t bytes = 0;
                while (s.step()) {
                    // A rebuild can begin after the scheduler state read. Resolve
                    // the layout on the same SQLite snapshot as the first job.
                    if (jobs.empty())
                        state = store.database(project, name);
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
            if (state["role"] == "log" && (jobs.empty() || jobs[0]["kind"] == "search_log")) {
                const auto path = fs::path(name);
                if (!fs::exists(path / "iamglass")) {
                    require(state["applied"] == 0, "Missing existing search log index");
                    create_index(path, str(state["layout"], "delta"), 1, 0);
                }
                require(index_identity(path) == state["layout"]["delta"],
                        "Search log identity changed");
                Xapian::WritableDatabase db(path.string(), Xapian::DB_OPEN);
                const auto dictionary =
                    store.primary(project)["layout"].value("dictionary", std::string());
                if (dictionary != loaded_dictionary) {
                    configure_scws2(indexer, dictionary_path(".", dictionary));
                    loaded_dictionary = dictionary;
                }
                std::int64_t last = std::stoll(db.get_metadata("xs.applied"));
                if (!jobs.empty() || log_maintenance_due(state["layout"], log_retention_days)) {
                    db.begin_transaction();
                    const auto maintenance_day = log_day(wall_time_ms());
                    if (log_maintenance_due(state["layout"], log_retention_days))
                        prune_search_counts(db, log_retention_days, current);
                    for (const auto &job : jobs) {
                        require(job["kind"] == "search_log", "Invalid search log queue operation");
                        const auto sequence = job["id"].get<std::int64_t>();
                        if (sequence > last)
                            apply_search_counts(db, indexer, job["payload"], log_retention_days,
                                                current);
                        last = std::max<std::int64_t>(last, sequence);
                    }
                    {
                        ProjectGate gate(directory, true);
                        if (!current())
                            break;
                        db.set_metadata("xs.applied", std::to_string(last));
                        db.commit_transaction();
                    }
                    rpc("applied", last, {{"log_pruned_day", maintenance_day}});
                }
                bool worked = false;
                if (candidates_allowed)
                    worked = candidate_chunk(store, project, directory, db, indexer, current,
                                             [&](const json &progress) {
                                                 return rpc("candidate_progress", 0, progress);
                                             });
                if (jobs.empty() && !worked)
                    break;
                continue;
            }
            if (jobs.empty()) {
                // A crash after both native commits but before journal removal leaves no
                // uncommitted data when SQL has already acknowledged the same checkpoint.
                if (fs::exists(name + ".pending")) {
                    ProjectGate gate(directory, true);
                    if (!current())
                        break;
                    Xapian::Database delta(locate_index(".", online_components(state)[0]).string());
                    require(std::stoll(delta.get_metadata("xs.applied")) >=
                                state["accepted"].get<std::int64_t>(),
                            "Incomplete write journal");
                    clear_journal(name + ".pending");
                }
                break;
            }
            if (jobs[0]["kind"] == "synonyms") {
                const auto sequence = jobs[0]["id"].get<std::int64_t>();
                const auto components = online_components(state);
                std::vector<std::unique_ptr<Xapian::WritableDatabase>> handles;
                std::vector<Xapian::WritableDatabase *> targets;
                for (const auto &component : components) {
                    handles.push_back(std::make_unique<Xapian::WritableDatabase>(
                        locate_index(".", component).string(), Xapian::DB_OPEN));
                    targets.push_back(handles.back().get());
                    targets.back()->begin_transaction();
                }
                const std::int64_t checkpoint =
                    std::stoll(targets.front()->get_metadata("xs.applied"));
                if (sequence > checkpoint)
                    apply_synonyms(targets, jobs[0]["payload"], current);
                {
                    ProjectGate gate(directory, true);
                    if (!current())
                        break;
                    if (targets.size() > 1)
                        write_journal(name + ".pending", {{"delta", state["layout"]["delta"]},
                                                          {"sequence", sequence}});
                    if (targets.size() > 1)
                        targets.back()->commit_transaction();
                    targets.front()->set_metadata("xs.applied",
                                                  std::to_string(std::max(checkpoint, sequence)));
                    targets.front()->commit_transaction();
                    clear_journal(name + ".pending");
                }
                rpc("applied", sequence,
                    {{"metrics", index_metrics(*targets.front(), fs::path(name))}});
                continue;
            }
            const auto generation = jobs[0]["generation"].get<int>();
            const auto kind = jobs[0]["kind"].get<std::string>();
            const auto sequence = jobs[0]["id"].get<std::int64_t>();
            if (kind == "publish") {
                const auto delta_id = store.new_id();
                create_index(prepared_path(delta_id), delta_id, generation, sequence);
                const auto rebuild_id = str(state["layout"]["rebuild"], "id");
                auto rebuild = locate_index(".", {rebuild_id, name + "_re", generation});
                {
                    std::vector<fs::path> sources;
                    for (const auto &component : online_components(state))
                        sources.push_back(locate_index(".", component));
                    Xapian::WritableDatabase target(rebuild.string(), Xapian::DB_OPEN);
                    replace_synonyms(target, sources);
                    target.set_metadata("xs.applied", std::to_string(sequence));
                    target.commit();
                }
                auto result = rpc("prepare_publication", sequence, {{"delta", delta_id}});
                publish(result.at("publication"));
                continue;
            }
            if (kind == "cancel") {
                const auto &rebuild = state["layout"]["rebuild"];
                const auto id = str(rebuild, "id");
                {
                    ProjectGate gate(directory, true);
                    if (!current())
                        break;
                    auto source = fs::path(name + "_re"), target = retired_path(id);
                    if (index_identity(source) == id) {
                        fs::rename(source, target);
                        sync_index_directory(".");
                    }
                }
                rpc("cancel", sequence);
                continue;
            }
            const bool online = generation == state["active_generation"].get<int>();
            const auto &layout = state["layout"];
            const auto physical_id =
                online ? str(layout, "delta") : str(layout.at("rebuild"), "id");
            const auto path = fs::path(online ? name : name + "_re");
            const auto dictionary =
                (online ? layout : layout.at("rebuild")).value("dictionary", std::string());
            if (dictionary != loaded_dictionary) {
                configure_scws2(indexer, dictionary_path(".", dictionary));
                loaded_dictionary = dictionary;
            }
            if (!current())
                break;
            if (!fs::exists(path / "iamglass")) {
                require(kind == "init", "Missing active native index");
                create_index(path, physical_id, generation, 0);
            }
            require(index_identity(path) == physical_id, "Native index identity changed");
            directory.touch("reader." + name + ".g" + std::to_string(generation) + ".lock");
            Xapian::WritableDatabase db(path.string(), Xapian::DB_OPEN);
            std::unique_ptr<Xapian::WritableDatabase> archive;
            if (online && layout.contains("archive"))
                archive = std::make_unique<Xapian::WritableDatabase>(
                    locate_index(".", online_components(state)[1]).string(), Xapian::DB_OPEN);
            const std::int64_t applied = std::stoll(db.get_metadata("xs.applied"));
            auto last = applied;
            CandidateChanges changes(online && state["role"] == "primary",
                                     fs::exists(name + ".pending"));
            // A native commit may outlive its SQL acknowledgement. Preserve its
            // dirty terms before a later batch replaces the native checkpoint.
            if (changes.enabled && applied > state["applied"].get<std::int64_t>())
                changes.restore(
                    json::parse(db.get_metadata("xs.candidate_changes"), nullptr, false),
                    generation, applied);
            db.begin_transaction();
            if (archive)
                archive->begin_transaction();
            for (const auto &job : jobs) {
                const auto k = job["kind"].get<std::string>();
                if (job["generation"].get<int>() != generation || k == "publish" || k == "cancel" ||
                    k == "synonyms")
                    break;
                const auto seq = job["id"].get<std::int64_t>();
                if (seq > applied) {
                    if (k == "upsert") {
                        for (const auto &document : job["payload"]) {
                            if (getppid() != owner || !directory.current())
                                throw std::runtime_error("Index owner or project was removed");
                            const auto key = key_term(document["id"].get<std::string>());
                            changes.capture(db, key);
                            if (archive) {
                                changes.capture(*archive, key);
                                archive->delete_document(key);
                            }
                            const auto document_id =
                                index_document(db, indexer, job["schema"], document, name);
                            if (changes.enabled && !changes.full)
                                changes.capture(db.get_document(document_id));
                        }
                    } else if (k == "delete") {
                        const auto term = key_term(job["payload"]["id"].get<std::string>());
                        changes.capture(db, term);
                        if (archive) {
                            changes.capture(*archive, term);
                            archive->delete_document(term);
                        }
                        db.delete_document(term);
                    } else if (k == "delete_ids" || k == "delete_terms") {
                        auto alive = [&] { return getppid() == owner && directory.current(); };
                        for (const auto &value : job["payload"]) {
                            const auto literal = value.get<std::string>();
                            const auto term = k == "delete_ids" ? key_term(literal) : literal;
                            if (archive)
                                erase_matching(*archive, term, changes, alive);
                            erase_matching(db, term, changes, alive);
                        }
                    } else if (k != "init")
                        throw std::runtime_error("Unknown queue operation");
                }
                last = std::max(last, seq);
            }
            {
                ProjectGate gate(directory, true);
                if (!current())
                    break;
                if (archive)
                    write_journal(name + ".pending", {{"delta", physical_id},
                                                      {"archive", layout["archive"]},
                                                      {"generation", generation},
                                                      {"sequence", last}});
                // Archive first, then delta+checkpoint. Retained queue makes replay idempotent.
                if (archive)
                    archive->commit_transaction();
                db.set_metadata("xs.applied", std::to_string(last));
                if (changes.enabled && last > applied)
                    db.set_metadata("xs.candidate_changes", changes.data(generation, last).dump());
                db.commit_transaction();
                clear_journal(name + ".pending");
            }
            json extra = json::object();
            if (online) {
                extra["metrics"] = index_metrics(db, path);
                if (state["role"] == "primary") {
                    const auto saved = db.get_metadata("xs.candidate_changes");
                    auto changes = json::parse(saved, nullptr, false);
                    if (changes.is_object() && changes.contains("sequence") &&
                        changes["sequence"] == last && changes.contains("generation") &&
                        changes["generation"] == generation && changes.contains("terms") &&
                        changes["terms"].is_array() && changes.contains("full") &&
                        changes["full"].is_boolean())
                        extra["candidate_changes"] = std::move(changes);
                    else
                        extra["candidate_changes"] = {{"generation", generation},
                                                      {"sequence", last},
                                                      {"full", true},
                                                      {"terms", json::array()}};
                }
            }
            rpc("applied", last, extra);
        }
        close(lock);
        return 0;
    } catch (const Xapian::Error &e) {
        std::cerr << "importer xapian: " << e.get_description() << '\n';
        try {
            report_import(root, project, name, "failed", 0, epoch, identity, writer_nonce,
                          e.get_description(), e.get_type());
        } catch (...) {
        }
    } catch (const std::exception &e) {
        std::cerr << "importer: " << e.what() << '\n';
        try {
            report_import(root, project, name, "failed", 0, epoch, identity, writer_nonce, e.what(),
                          "exception");
        } catch (...) {
        }
    }
    close(lock);
    return 1;
}
int prepare_reset(const fs::path &root, const std::string &project, const std::string &identity,
                  int generation, std::int64_t sequence, int owner, const std::string &delta_id) {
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
    int lock =
        open((name + ".import.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) < 0) {
        if (lock >= 0)
            close(lock);
        throw std::runtime_error("Index writer is still active");
    }
    try {
        std::vector<fs::path> sources;
        for (const auto &component : online_components(primary))
            sources.push_back(locate_index(".", component));
        const auto path = prepared_path(delta_id);
        create_index(path, delta_id, generation, sequence);
        {
            Xapian::WritableDatabase target(path.string(), Xapian::DB_OPEN);
            replace_synonyms(target, sources);
            auto pending = store.sql("SELECT payload FROM queue WHERE project=? AND db=? AND "
                                     "kind='synonyms' ORDER BY id");
            pending.bind(1, project).bind(2, name);
            while (pending.step())
                apply_synonyms({&target}, json::parse(pending.text(0)),
                               [&] { return getppid() == owner && directory.current(); });
            if (getppid() != owner || !directory.current())
                throw std::runtime_error("Reset owner or project was removed");
            target.commit();
        }
        directory.touch("reader." + name + ".g" + std::to_string(generation) + ".lock");
        close(lock);
        return getppid() == owner && directory.current() ? 0 : 1;
    } catch (...) {
        close(lock);
        throw;
    }
}
int publish_index(const fs::path &root, const std::string &project, const std::string &name,
                  const std::string &identity, std::int64_t epoch, const std::string &publication,
                  int owner) {
    ProjectDirectory directory(project_directory(root, project));
    directory.enter();
    Store store(".", false, true);
    auto current = [&] {
        const auto state = store.database(project, name);
        return getppid() == owner && directory.current() && store.identity() == identity &&
               state["retry_epoch"] == epoch && state["layout"].contains("publication") &&
               state["layout"]["publication"]["id"] == publication;
    };
    require(current(), "Publication became obsolete");
    move_publication(directory, ".", store.database(project, name)["layout"]["publication"],
                     current);
    return 0;
}
json search(const fs::path &root, const std::string &project, const json &schema,
            const json &databases, const json &body, std::string *log_text) {
    const auto started = monotonic_us();
    auto elapsed_ms = [&] { return static_cast<double>(monotonic_us() - started) / 1000.0; };
    keys(body, {"query", "limit", "offset", "filters", "sort", "synonyms", "synonym_weight",
                "collapse", "facets", "default_op", "sort_mode", "match_info", "diagnostics",
                "snippets", "boost", "weighting", "cutoff"});
    const bool diagnostics_only = SearchOptions::diagnostic_mode(body) == 2;
    json diagnostic_options;
    if (diagnostics_only) {
        diagnostic_options = {{"diagnostics", 2}};
        if (body.contains("default_op"))
            diagnostic_options["default_op"] = body["default_op"];
    }
    const auto &result_options = diagnostics_only ? diagnostic_options : body;
    SynonymOptions synonyms(body);
    const SearchQuery requested(body);
    auto number = [&](const char *key, int def, int max) {
        if (!result_options.contains(key))
            return def;
        require(result_options[key].is_number_integer() && result_options[key] >= 0 &&
                    result_options[key] <= max,
                std::string(key) + " out of range");
        return result_options[key].get<int>();
    };
    int limit = number("limit", 10, 100), offset = number("offset", 0, 10000);
    IndexView view(root, project, databases);
    auto &combined = view.combined;
    Xapian::QueryParser qp;
    const auto dictionary =
        dictionary_path(project_directory(root, project),
                        databases.front()["layout"].value("dictionary", std::string()));
    configure_scws2(qp, dictionary);
    qp.set_database(combined);
    synonyms.configure(qp);
    auto plan = field_plan(schema);
    const SearchOptions options(result_options, *plan);
    qp.set_default_op(options.query_operator());
    bool custom_mixed = false;
    for (const auto &field : plan->fields)
        if (field.mixed() && field.tokenizer.kind != TokenKind::Default)
            custom_mixed = true;
    auto raw = std::make_shared<std::map<std::string, std::string>>();
    for (const auto &f : plan->fields) {
        if (f.self() && !f.primary() && f.tokenizer.kind == TokenKind::Default)
            qp.add_prefix(query_alias(f.vno), prefix(f.vno));
        else
            qp.add_prefix(query_alias(f.vno),
                          (new TokenFieldProcessor(f, raw, combined, synonyms))->release());
    }
    if (custom_mixed)
        qp.add_prefix("",
                      (new MixedProcessor(plan, raw, combined, synonyms, dictionary))->release());
    Xapian::Query query = requested.build([&](const std::string &text) {
        query_checkpoint();
        auto input = prepare_query(text, *plan, custom_mixed, raw);
        return qp.parse_query(input.text, synonyms.flags());
    });
    check_positions(query, *plan);
    const auto text_query = query;
    std::unique_ptr<Snippets> snippets;
    if (result_options.contains("snippets"))
        snippets = std::make_unique<Snippets>(result_options["snippets"], *plan, text_query, qp);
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
    std::unique_ptr<FacetCollector> facets;
    if (result_options.contains("facets"))
        facets = std::make_unique<FacetCollector>(result_options["facets"], *plan);
    const Field *collapse_field = nullptr;
    int collapse_max = 1;
    if (result_options.contains("collapse")) {
        const auto &option = result_options["collapse"];
        keys(option, {"field", "max"});
        collapse_field = &plan->at(str(option, "field"));
        require(collapse_field->sortable,
                "Collapsing requires sortable=true: " + collapse_field->name);
        if (option.contains("max")) {
            require(option["max"].is_number_integer() && option["max"] >= 1 && option["max"] <= 100,
                    "collapse.max must be between 1 and 100");
            collapse_max = option["max"].get<int>();
        }
    }
    auto diagnostics = [&] {
        auto result =
            query_diagnostics(text_query, *plan, options, body.value("filters", json::array()));
        result["description"] = query.get_description();
        return result;
    };
    if (diagnostics_only) {
        json response = {{"diagnostics", diagnostics()}, {"elapsed_ms", elapsed_ms()}};
        if (response.dump().size() > 4 * 1024 * 1024)
            throw Error(413, "result_too_large",
                        "Diagnostics exceed 4 MiB; reduce query expansion");
        return response;
    }
    auto sort_key = options.sort_key();
    Xapian::Enquire enquire(combined);
    options.configure_scoring(enquire);
    const bool pre_cutoff_facets = facets && (options.cutoff_percent || options.cutoff_weight);
    std::optional<Xapian::MSet> facet_matches;
    if (pre_cutoff_facets) {
        Xapian::Enquire aggregation(combined);
        options.configure_scoring(aggregation, false);
        aggregation.set_query(query);
        aggregation.add_matchspy(facets.get());
        facet_matches = aggregation.get_mset(0, 0, facets->check_at_least(combined.get_doccount()));
    } else if (facets)
        enquire.add_matchspy(facets.get());
    enquire.set_query(query);
    if (sort_key) {
        if (options.sort_mode == "relevance")
            enquire.set_sort_by_relevance_then_key(sort_key.get(), false);
        else
            enquire.set_sort_by_key_then_relevance(sort_key.get(), false);
    }
    if (collapse_field)
        enquire.set_collapse_key(collapse_field->vno, collapse_max);
    enquire.set_query(query);
    auto matches = enquire.get_mset(
        offset, limit,
        facets && !pre_cutoff_facets ? facets->check_at_least(combined.get_doccount()) : 0);
    json hits = json::array();
    std::size_t bytes = 0;
    for (auto it = matches.begin(); it != matches.end(); ++it) {
        query_checkpoint();
        const auto document = it.get_document();
        auto data = json::parse(document.get_data());
        json hit = {{"rank", it.get_rank() + 1},
                    {"weight", it.get_weight()},
                    {"percent", it.get_percent()},
                    {"fields", stored_fields(data, schema)}};
        if (options.geography)
            if (const auto distance = options.geography->distance(document))
                hit["distance"] = *distance;
        if (snippets)
            hit["snippets"] = snippets->for_hit(hit["fields"]);
        if (options.match_info)
            hit["match"] = matching_info(enquire, it, *plan);
        if (collapse_field)
            hit["collapse"] = {{"others_lower_bound", it.get_collapse_count()}};
        bytes += hit.dump().size();
        if (bytes > 4 * 1024 * 1024)
            throw Error(413, "result_too_large", "Result exceeds 4 MiB; reduce limit");
        hits.push_back(std::move(hit));
    }
    if (log_text && limit > 0 && offset == 0 && !hits.empty() && requested.log_input()) {
        try {
            // Reparse without synonym expansion or custom-field markers in the unfielded
            // input. Field-scoped branches get a reserved prefix and are excluded below.
            Xapian::QueryParser logger;
            configure_scws2(logger, dictionary);
            logger.set_database(combined);
            logger.set_default_op(Xapian::Query::OP_AND);
            logger.set_scws2_scale(0.0);
            for (const auto &field : plan->fields)
                logger.add_prefix(query_alias(field.vno), "Q");
            std::vector<std::pair<Xapian::termpos, std::string>> words;
            std::function<void(const Xapian::Query &)> visit = [&](const Xapian::Query &part) {
                if (part.get_type() == Xapian::Query::LEAF_TERM) {
                    auto term = part.get_terms_begin();
                    if (term != part.get_terms_end() && !(*term).empty() &&
                        !((*term)[0] >= 'A' && (*term)[0] <= 'Z'))
                        words.emplace_back(part.get_leaf_pos(), *term);
                    return;
                }
                const auto count = part.get_num_subqueries();
                const auto kind = part.get_type();
                for (std::size_t i = 0; i < count; ++i) {
                    if (i &&
                        (kind == Xapian::Query::OP_AND_NOT || kind == Xapian::Query::OP_AND_MAYBE ||
                         kind == Xapian::Query::OP_FILTER || kind == Xapian::Query::OP_MAX ||
                         kind == Xapian::Query::OP_SYNONYM))
                        break;
                    visit(part.get_subquery(i));
                }
            };
            std::string normalized;
            for (const auto &text : requested.logging_inputs()) {
                words.clear();
                const auto clean_input = prepare_query(text, *plan, false);
                visit(logger.parse_query(clean_input.text, Xapian::QueryParser::FLAG_DEFAULT));
                std::stable_sort(words.begin(), words.end(),
                                 [](const auto &a, const auto &b) { return a.first < b.first; });
                words.erase(std::unique(words.begin(), words.end()), words.end());
                for (const auto &word : words) {
                    if (!normalized.empty())
                        normalized += ' ';
                    normalized += word.second;
                }
            }
            if (!normalized.empty() && normalized.size() <= 180)
                *log_text = std::move(normalized);
        } catch (const Xapian::Error &) {
        } catch (const std::exception &) {
            // Diagnostics/statistics must not change a successful business query response.
        }
    }
    json result = {{"hits", hits},
                   {"total",
                    {{"estimated", matches.get_matches_estimated()},
                     {"lower_bound", matches.get_matches_lower_bound()},
                     {"upper_bound", matches.get_matches_upper_bound()}}},
                   {"offset", offset},
                   {"limit", limit}};
    if (collapse_field)
        result["collapse"] = {{"field", collapse_field->name},
                              {"max", collapse_max},
                              {"uncollapsed_total",
                               {{"estimated", matches.get_uncollapsed_matches_estimated()},
                                {"lower_bound", matches.get_uncollapsed_matches_lower_bound()},
                                {"upper_bound", matches.get_uncollapsed_matches_upper_bound()}}}};
    if (options.diagnostics)
        result["diagnostics"] = diagnostics();
    if (facets) {
        result["facets"] = facets->result(facet_matches ? *facet_matches : matches);
        if (pre_cutoff_facets)
            result["facets"]["before_cutoff"] = true;
    }
    if (options.geography) {
        result["geo"] = options.geography->configuration;
        result["geo"]["unit"] = "m";
    }
    result["elapsed_ms"] = elapsed_ms();
    if (facets || options.diagnostics || options.match_info || options.geography || snippets) {
        if (result.dump().size() > 4 * 1024 * 1024)
            throw Error(413, "result_too_large",
                        "Result exceeds 4 MiB; reduce hits, facets or diagnostics");
    }
    return result;
}
Reply read_synonyms(const fs::path &root, const std::string &project, const json &states,
                    const json &options, bool export_text) {
    IndexView view(root, project, states);
    if (export_text)
        return {200, synonym_export(view.combined), "text/plain; charset=utf-8"};
    return Reply::data(200, synonym_page(view.combined, options));
}
json read_document(const fs::path &root, const std::string &project, const json &schema,
                   const json &states, const std::string &id) {
    IndexView view(root, project, states);
    for (auto &index : view.indexes) {
        auto it = index.postlist_begin(key_term(id));
        if (it == index.postlist_end(key_term(id)))
            continue;
        auto data = json::parse(index.get_document(*it).get_data());
        return {{"id", id}, {"fields", stored_fields(data, schema)}};
    }
    throw Error(404, "document_not_found", "Document not found");
}
json search_auxiliary(const fs::path &root, const std::string &project, const json &schema,
                      const json &business_states, const json &log_states, const std::string &mode,
                      const json &body) {
    keys(body, {"query", "limit"});
    const auto input = str(body, "query");
    require(input.size() <= 180, "Auxiliary query exceeds 180 bytes");
    int limit = 10;
    if (body.contains("limit")) {
        require(body["limit"].is_number_integer() && body["limit"] >= 0 && body["limit"] <= 20,
                "limit must be between 0 and 20");
        limit = body["limit"].get<int>();
    }
    json result = {{"items", json::array()}, {"limit", limit}};
    auto canonical = [](const std::string &text) {
        std::string value;
        for (auto it = Xapian::Utf8Iterator(text); it != Xapian::Utf8Iterator(); ++it) {
            if (!Xapian::Unicode::is_whitespace(*it))
                Xapian::Unicode::append_utf8(value, Xapian::Unicode::tolower(*it));
        }
        return value;
    };
    for (auto it = Xapian::Utf8Iterator(input); it != Xapian::Utf8Iterator(); ++it)
        require(*it <= 0x10ffff &&
                    (Xapian::Unicode::get_category(*it) != Xapian::Unicode::CONTROL ||
                     Xapian::Unicode::is_whitespace(*it)),
                "Invalid auxiliary query character");
    const auto normalized = canonical(input);
    if (!limit || normalized.empty() || log_states.empty())
        return result;
    for (const auto &component : online_components(log_states.front()))
        if (!fs::exists(locate_index(project_directory(root, project), component) / "iamglass"))
            return result;
    IndexView candidates(root, project, log_states), business(root, project, business_states);
    auto &db = candidates.combined;
    const auto dictionary =
        dictionary_path(project_directory(root, project),
                        business_states.front()["layout"].value("dictionary", std::string()));
    std::vector<Xapian::Query> phases;
    auto either = [](const std::vector<Xapian::Query> &queries) {
        return Xapian::Query(Xapian::Query::OP_OR, queries.begin(), queries.end());
    };
    if (mode == "suggest") {
        auto prefix_query = [](const std::string &ns, const std::string &text) {
            auto n = std::distance(Xapian::Utf8Iterator(text), Xapian::Utf8Iterator());
            if (n <= 32)
                return Xapian::Query(ns + text);
            // Longer inputs use exact-value terms, with a bounded native expansion.
            return Xapian::Query(Xapian::Query::OP_WILDCARD, (ns == "C" ? "K" : ns + "=") + text,
                                 256, Xapian::Query::WILDCARD_LIMIT_FIRST);
        };
        phases.push_back(prefix_query("C", Xapian::Unicode::tolower(input)));
        std::vector<Xapian::Query> aliases;
        for (const auto &form : phonetics(input)) {
            aliases.push_back(prefix_query("P", form.full));
            aliases.push_back(prefix_query("B", form.full));
        }
        phases.push_back(either(aliases));
    } else if (mode == "related") {
        Xapian::QueryParser parser;
        configure_scws2(parser, dictionary);
        parser.set_database(db);
        parser.set_default_op(Xapian::Query::OP_OR);
        phases.push_back(parser.parse_query(input, 0, "R"));
    } else {
        std::vector<Xapian::Query> exact, fuzzy, spelling;
        for (const auto &form : phonetics(input)) {
            exact.emplace_back("P=" + form.full);
            exact.emplace_back("B=" + form.full);
            fuzzy.emplace_back("F=" + form.fuzzy);
            if (form.full.size() >= 3 && form.full.size() <= 64)
                spelling.emplace_back(Xapian::Query::OP_EDIT_DISTANCE, "P=" + form.full, 256,
                                      Xapian::Query::WILDCARD_LIMIT_FIRST, Xapian::Query::OP_OR,
                                      form.full.size() < 5 ? 1 : 2, 2);
        }
        phases.push_back(either(exact));
        phases.push_back(either(fuzzy));
        // Xapian's spelling table includes the original words and their full pinyin.
        const auto corrected =
            db.get_spelling_suggestion(normalized, normalized.size() < 5 ? 1 : 2);
        if (!corrected.empty()) {
            spelling.emplace_back("K" + corrected);
            spelling.emplace_back("P=" + corrected);
        }
        if (normalized.size() >= 3 && normalized.size() <= 64)
            spelling.emplace_back(Xapian::Query::OP_EDIT_DISTANCE, "K" + normalized, 256,
                                  Xapian::Query::WILDCARD_LIMIT_FIRST, Xapian::Query::OP_OR,
                                  normalized.size() < 5 ? 1 : 2, 1);
        phases.push_back(either(spelling));
    }
    std::set<std::string> seen;
    auto plan = field_plan(schema);
    SynonymOptions options(json{{"synonyms", false}});
    unsigned examined = 0;
    for (const auto &phase : phases) {
        query_checkpoint();
        if (phase.empty())
            continue;
        Xapian::Enquire enquire(db);
        enquire.set_query(Xapian::Query(Xapian::Query::OP_AND, Xapian::Query("T"), phase));
        Xapian::MultiValueKeyMaker sort;
        sort.add_value(0, true);
        sort.add_value(2, true);
        sort.add_value(1);
        if (mode == "related")
            enquire.set_sort_by_relevance_then_key(&sort, false);
        else
            enquire.set_sort_by_key(&sort, false);
        const auto page = enquire.get_mset(0, 100);
        for (auto it = page.begin(); it != page.end(); ++it) {
            query_checkpoint();
            const auto data = json::parse(it.get_document().get_data());
            const auto key = str(data, "text"), unique = canonical(key);
            if (unique == normalized || !seen.insert(unique).second)
                continue;
            if (++examined > 100)
                break;
            // Historical candidates can outlive deleted business data. Validate a
            // literal default-field query before exposing a dead suggestion.
            auto raw = std::make_shared<std::map<std::string, std::string>>();
            raw->emplace("candidate", key);
            MixedProcessor processor(plan, raw, business.combined, options, dictionary);
            Xapian::Enquire verify(business.combined);
            verify.set_query(processor("candidate"));
            if (verify.get_mset(0, 1).empty())
                continue;
            result["items"].push_back({{"text", key}, {"count", data.at("count")}});
            if (result["items"].size() >= static_cast<std::size_t>(limit))
                return result;
        }
        if (examined >= 100)
            break;
    }
    return result;
}
} // namespace xs
