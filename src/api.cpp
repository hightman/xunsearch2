#include "storage.hpp"
#include "runtime.hpp"
#include "diagnostics.hpp"
#include "resources.hpp"
#include "ipc.hpp"
#include "fields.hpp"
#include "index_storage.hpp"
#include "synonyms.hpp"
#include "dictionary.hpp"
#include "search_log.hpp"
#include "candidates.hpp"
#include "authorization.hpp"
#include <event2/keyvalq_struct.h>
#include <event2/http.h>
#include <xapian.h>
#include <shared_mutex>
#include <set>
#include <iostream>
#include <fcntl.h>
#include <unistd.h>
#include <cstdlib>
#include <spawn.h>
#include <sys/wait.h>
#include <cerrno>
extern char **environ;
namespace xs {
namespace {
std::vector<std::string> split_path(const std::string &path) {
    require(path.size() <= 2048, "URI too long");
    auto *uri = evhttp_uri_parse(path.c_str());
    require(uri, "Invalid URI");
    const char *raw = evhttp_uri_get_path(uri);
    std::string value = raw ? raw : "/";
    bool has_query = evhttp_uri_get_query(uri) != nullptr;
    evhttp_uri_free(uri);
    std::vector<std::string> parts;
    std::size_t start = 1;
    while (start < value.size()) {
        auto end = value.find('/', start);
        if (end == std::string::npos)
            end = value.size();
        auto encoded = value.substr(start, end - start);
        std::size_t size = 0;
        char *decoded = evhttp_uridecode(encoded.c_str(), 0, &size);
        require(decoded, "Invalid path encoding");
        std::string piece(decoded, size);
        free(decoded);
        require(!piece.empty() && piece.find('\0') == std::string::npos, "Invalid path segment");
        parts.push_back(std::move(piece));
        start = end + 1;
    }
    require(!has_query || (parts.size() == 5 && parts[0] == "api" && parts[1] == "v1" &&
                           parts[2] == "projects" && parts[4] == "synonyms"),
            "Use a JSON body rather than URL query parameters");
    return parts;
}
json synonym_options(const Request &request) {
    auto *uri = evhttp_uri_parse(request.path.c_str());
    require(uri, "Invalid URI");
    const auto *raw = evhttp_uri_get_query(uri);
    std::string query = raw ? raw : "";
    evhttp_uri_free(uri);
    json options = json::object();
    require(query.find("%00") == std::string::npos, "Invalid NUL in synonym list parameters");
    if (!query.empty()) {
        evkeyvalq entries;
        if (evhttp_parse_query_str(query.c_str(), &entries) < 0) {
            evhttp_clear_headers(&entries);
            throw Error(400, "invalid_request", "Invalid synonym list parameters");
        }
        try {
            for (auto *entry = entries.tqh_first; entry; entry = entry->next.tqe_next) {
                std::string key = entry->key, value = entry->value;
                require(!options.contains(key), "Duplicate synonym list parameter");
                require(key == "limit" || key == "after" || key == "prefix" || key == "format",
                        "Unknown synonym list parameter");
                if (key == "limit") {
                    require(!value.empty() && value.size() <= 4 &&
                                std::all_of(value.begin(), value.end(),
                                            [](char c) { return c >= '0' && c <= '9'; }),
                            "Invalid synonym page limit");
                    const auto n = std::stoi(value);
                    require(n >= 1 && n <= 1000, "Synonym page limit must be 1..1000");
                    options[key] = n;
                } else if (key == "format") {
                    require(value == "json" || value == "text",
                            "Synonym format must be json or text");
                    options[key] = value;
                } else {
                    if (!value.empty())
                        valid_literal_term(value);
                    options[key] = Xapian::Unicode::tolower(value);
                }
            }
        } catch (...) {
            evhttp_clear_headers(&entries);
            throw;
        }
        evhttp_clear_headers(&entries);
    }
    if (options.value("format", std::string()) == "text")
        require(options.size() == 1, "Text export cannot be combined with page parameters");
    return options;
}
json body_json(const Request &request) {
    if (request.body.empty())
        return json::object();
    require(request.body.find('\0') == std::string::npos, "Unexpected NUL in JSON body");
    return json::parse(request.body, [](int depth, json::parse_event_t, json &) {
        require(depth <= 64, "JSON nesting exceeds 64 levels");
        return true;
    });
}
Reply accepted(std::int64_t seq) {
    return Reply::data(202, {{"accepted", true}, {"sequence", seq}});
}
void writable(const json &db) {
    if (db.contains("layout") && db["layout"].contains("publication") &&
        db["layout"]["publication"]["kind"] == "reset")
        throw Error(409, "resetting", "Project reset is being published");
    if (db["error"] != "")
        throw Error(503, "importer_failed",
                    "Project index processing failed; inspect status and retry");
    if (db["mode"] == "canceling")
        throw Error(409, "canceling", "Project rebuild is being canceled");
}
json project_response(const std::string &project, const json &schema, const json &extra) {
    auto result = public_schema(schema);
    result["name"] = project;
    result.update(extra);
    return result;
}
class PausedImports {
    const Config &config_;
    std::string project_;

  public:
    PausedImports(const Config &config, const std::string &project)
        : config_(config), project_(project) {
        if (!config.pause_importers)
            throw std::runtime_error("Importer control is unavailable");
        config.pause_importers(project);
    }
    ~PausedImports() { config_.resume_importers(project_); }
};
void sync_directory(const fs::path &path) {
    int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        throw std::runtime_error("Cannot open directory for sync");
    int result = fsync(fd);
    close(fd);
    if (result < 0)
        throw std::runtime_error("Cannot sync directory");
}
json reset_project(const Config &config, const std::string &project, Store &store,
                   ProjectDirectory &directory, json schema, const json *password = nullptr) {
    PausedImports pause(config, project);
    ProjectGate gate(directory, true);
    if (!directory.current())
        throw Error(404, "project_not_found", "Project was removed or replaced");
    const auto identity = store.identity();
    auto main = store.primary(project);
    const auto name = main["name"].get<std::string>();
    const auto delta_id = store.new_id();
    const auto dictionary =
        freeze_dictionary(store, directory, project_directory(config.root, project),
                          main["layout"].value("dictionary", std::string()));
    auto spawn = [&](std::vector<std::string> values) {
        std::vector<char *> args{const_cast<char *>(config.executable.c_str())};
        for (auto &value : values)
            args.push_back(value.data());
        args.push_back(nullptr);
        pid_t pid;
        if (posix_spawn(&pid, config.executable.c_str(), nullptr, nullptr, args.data(), environ))
            throw Error(503, "reset_prepare_failed", "Cannot start reset preparation");
        int status;
        while (waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR)
                throw std::runtime_error("Cannot wait for reset helper");
        }
        if (!directory.current())
            throw Error(404, "project_not_found", "Project was removed or replaced");
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
            throw Error(503, "reset_prepare_failed", "Cannot publish reset; inspect server log");
    };
    spawn({"--prepare-reset", config.root.string(), project, identity,
           std::to_string(main["next_generation"].get<int>()),
           std::to_string(main["accepted"].get<std::int64_t>()), std::to_string(getpid()),
           delta_id});
    schema["revision"] = store.project(project)["revision"].get<std::int64_t>() + 1;
    auto plan =
        reset_publication(store, main, delta_id, schema, project_directory(config.root, project));
    plan["dictionary"] = dictionary;
    if (password)
        plan["authorization"] = *password;
    auto layout = main["layout"];
    layout["publication"] = plan;
    store.begin();
    save_layout(store, project, name, layout);
    auto update =
        store.sql("UPDATE databases SET mode='publishing',next_generation=next_generation+1,"
                  "retry_epoch=retry_epoch+1,writer_nonce='',error='' WHERE project=? AND name=?");
    update.bind(1, project).bind(2, name).step();
    store.commit();
    spawn({"--publish-index", config.root.string(), project, name, identity,
           std::to_string(main["retry_epoch"].get<std::int64_t>() + 1), str(plan, "id"),
           std::to_string(getpid())});
    store.begin();
    auto ticket = change_barrier(config, store);
    auto discarded = finish_publication(store, project, name, str(plan, "id"));
    store.commit();
    config.runtime->publish(ticket);
    directory.remove_file(name + ".pending");
    directory.remove_file(name + ".pending.tmp");
    return project_response(project, schema,
                            {{"result", "reset"},
                             {"discarded", discarded},
                             {"authorization", authorization_info(store, project)}});
}
std::shared_ptr<ReplyScope> ensure_query_current(const Config &config, const std::string &project,
                                                 const std::string &identity, const json &schema) {
    ProjectDirectory directory(project_directory(config.root, project));
    ProjectGate gate(directory, false);
    Store current(project_directory(config.root, project), false, true);
    if (!directory.current() || current.identity() != identity ||
        current.project(project)["revision"] != schema["revision"])
        throw Error(409, "project_changed", "Project changed during query; retry the request");
    return reply_scope(config, project, directory, current);
}
} // namespace
bool is_query_request(const Request &request) {
    if (request.method == "GET")
        return true;
    if (request.method != "POST")
        return false;
    try {
        auto path = split_path(request.path);
        return path.size() == 5 && path[0] == "api" && path[1] == "v1" && path[2] == "projects" &&
               (path[4] == "search" || path[4] == "tokenize" || path[4] == "hot" ||
                path[4] == "suggest" || path[4] == "related" || path[4] == "correct");
    } catch (const std::exception &) {
        return false;
    }
}
Reply execute(const Config &config, const Request &request) {
    const bool query = is_query_request(request);
    if (!config.coordinator && !query) {
        try {
            auto forwarded = request;
            auto path = split_path(request.path);
            const bool project_path =
                path.size() >= 4 && path[0] == "api" && path[1] == "v1" && path[2] == "projects";
            if (project_path && !(path.size() == 4 && request.method == "PUT" &&
                                  !fs::exists(project_directory(config.root, path[3])))) {
                valid_name(path[3]);
                ProjectDirectory directory(project_directory(config.root, path[3]));
                ProjectGate snapshot(directory, false);
                Store store(project_directory(config.root, path[3]), false, true);
                authorize_project(config, request, path[3], store);
                forwarded.instance = store.identity();
                forwarded.revision = store.project(path[3])["revision"].get<std::int64_t>();
                if (!directory.current())
                    throw Error(404, "project_not_found", "Project was removed or replaced");
            } else
                authorize_service(config, request);
            return forward_request(config, forwarded);
        } catch (const std::exception &e) {
            return failure(e);
        }
    }
    try {
        auto path = split_path(request.path);
        const auto &method = request.method;
        const bool project_path =
            path.size() >= 4 && path[0] == "api" && path[1] == "v1" && path[2] == "projects";
        if (!project_path) {
            const bool documentation =
                method == "GET" && (path.empty() || path[0] == "docs" || path[0] == "openapi.json");
            authorize_service(config, request, documentation);
        }
        if (method == "GET" && path.empty())
            return {200, http_help, "text/html; charset=utf-8"};
        if (method == "GET" && path == std::vector<std::string>{"docs"})
            return {200, http_help, "text/html; charset=utf-8"};
        if (method == "GET" && path == std::vector<std::string>{"docs", "api"})
            return {200, api_ui, "text/html; charset=utf-8"};
        if (method == "GET" &&
            path == std::vector<std::string>{"docs", "api", "swagger-ui-bundle.js"})
            return {200, swagger_ui_js, "application/javascript; charset=utf-8"};
        if (method == "GET" && path == std::vector<std::string>{"docs", "api", "swagger-ui.css"})
            return {200, swagger_ui_css, "text/css; charset=utf-8"};
        if (method == "GET" && path == std::vector<std::string>{"openapi.json"})
            return {200, openapi_json, "application/json; charset=utf-8"};
        if (method == "GET" && path == std::vector<std::string>{"status"})
            return Reply::data(200, config.runtime->diagnostics(config));
        if (method == "GET" && path == std::vector<std::string>{"health", "live"})
            return Reply::data(200, {{"status", "live"}});
        if (method == "GET" && path == std::vector<std::string>{"health", "ready"}) {
            std::int64_t failures = 0;
            for (const auto &name : list_projects(config.root)) {
                try {
                    ProjectDirectory directory(project_directory(config.root, name));
                    if (!fs::is_regular_file(fs::symlink_status(
                            project_directory(config.root, name) / "publish.lock")))
                        throw std::runtime_error("Project publication lock is unavailable");
                    Store project_store(project_directory(config.root, name), false, true);
                    project_store.project(name);
                    if (!directory.current())
                        throw std::runtime_error("Project was replaced");
                    auto failed = project_store.sql("SELECT 1 FROM databases WHERE error!='' AND "
                                                    "role IN ('primary','archive') LIMIT 1");
                    failures += failed.step();
                } catch (const std::exception &) {
                    ++failures;
                }
            }
            return Reply::data(failures ? 503 : 200, {{"status", failures ? "degraded" : "ready"},
                                                      {"failed_projects", failures}});
        }
        require(path.size() >= 3 && path[0] == "api" && path[1] == "v1" && path[2] == "projects",
                "Unknown API path");
        if (path.size() == 3 && method == "GET") {
            return Reply::data(200, {{"projects", list_projects(config.root)}});
        }
        require(path.size() >= 4, "Project name is required");
        auto project = path[3];
        valid_name(project);
        const bool project_put = path.size() == 4 && method == "PUT";
        if (project_put && !fs::exists(project_directory(config.root, project))) {
            if (!request.instance.empty())
                throw Error(409, "project_changed", "Project was deleted before update");
            authorize_service(config, request);
            auto body = body_json(request);
            keys(body, {"fields", "password", "authorization", "name", "revision", "status",
                        "result", "discarded"});
            require(body.contains("fields"), "fields is required");
            std::optional<json> password;
            if (body.contains("password"))
                password = make_password_record(body["password"]);
            json schema = {{"format", 2}, {"revision", 1}, {"fields", make_fields(body["fields"])}};
            field_plan(schema);
            const auto destination = project_directory(config.root, project);
            if (fs::exists(fs::symlink_status(destination)))
                throw Error(409, "project_exists", "Project directory already exists");
            auto temporary = (config.root / "projects" / ".creating-XXXXXX").string();
            require(mkdtemp(temporary.data()) != nullptr, "Cannot prepare project directory");
            std::uint64_t creation_ticket = 0;
            try {
                {
                    Store store(temporary, true);
                    store.begin();
                    auto record = store.sql("INSERT INTO projects(name,schema) VALUES(?,?)");
                    record.bind(1, project).bind(2, schema.dump()).step();
                    auto layout = initial_layout(store);
                    auto db = store.sql("INSERT INTO databases(project,name,role,layout) "
                                        "VALUES(?,'db','primary',?)");
                    db.bind(1, project).bind(2, layout.dump()).step();
                    create_index(fs::path(temporary) / "db", str(layout, "delta"), 1, 0);
                    if (password)
                        set_project_password(store, *password);
                    creation_ticket = change_barrier(config, store);
                    store.commit();
                }
                {
                    ProjectDirectory staged(temporary);
                    staged.touch("publish.lock");
                    staged.touch("reader.db.g1.lock");
                    staged.touch("db.import.lock");
                }
                fs::rename(temporary, destination);
                int parent =
                    open((config.root / "projects").c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                if (parent < 0)
                    throw std::runtime_error("Cannot open project parent directory");
                const int synced = fsync(parent);
                close(parent);
                if (synced < 0)
                    throw std::runtime_error("Cannot sync project parent directory");
            } catch (...) {
                std::error_code error;
                fs::remove_all(temporary, error);
                throw;
            }
            config.runtime->publish(creation_ticket);
            return Reply::data(201,
                               project_response(project, schema,
                                                {{"result", "created"},
                                                 {"authorization",
                                                  {{"enabled", password && !password->is_null()},
                                                   {"username", project}}}}));
        }
        ProjectDirectory directory(project_directory(config.root, project));
        std::unique_ptr<ProjectGate> guard;
        if (query)
            guard = std::make_unique<ProjectGate>(directory, false);
        Store store(project_directory(config.root, project), false, !config.coordinator);
        if (!directory.current())
            throw Error(404, "project_not_found", "Project was removed or replaced");
        authorize_project(config, request, project, store);
        // The worker binds updates to an instance and leaves creates unbound.
        // A delayed create must never become a destructive schema replacement.
        if (project_put && request.instance.empty())
            throw Error(409, "project_changed", "Project was created before this write");
        const auto project_instance = store.identity();
        if (!request.instance.empty() && (request.instance != project_instance ||
                                          request.revision != store.project(project)["revision"]))
            throw Error(409, "project_changed",
                        "Project changed before the write was accepted; retry with current fields");
        if ((path.size() >= 5 &&
             (path[4] == "documents" || path[4] == "search" || path[4] == "rebuild" ||
              path[4] == "flush" ||
              path[4] == "retry" || path[4] == "synonyms" || path[4] == "dictionary" ||
              path[4] == "candidates" || path[4] == "tokenize" || path[4] == "suggest" ||
              path[4] == "related" || path[4] == "correct" || path[4] == "hot")) ||
            project_put || (path.size() == 4 && method == "DELETE"))
            check_admission(config, request, store);
        if (path.size() == 4 && method == "GET") {
            store.begin(false);
            auto schema = store.project(project);
            auto status = store.project_status(project, config);
            store.commit();
            return Reply::data(
                200, project_response(project, schema,
                                      {{"status", status},
                                       {"authorization", authorization_info(store, project)}}));
        }
        if (project_put) {
            auto body = body_json(request);
            keys(body, {"fields", "password", "authorization", "name", "revision", "status",
                        "result", "discarded"});
            auto schema = store.project(project);
            bool fields_changed = false;
            if (body.contains("fields")) {
                auto candidate = make_fields(body["fields"]);
                fields_changed = candidate != schema["fields"];
                schema["fields"] = std::move(candidate);
                field_plan(schema);
            }
            std::optional<json> password;
            if (body.contains("password"))
                password = make_password_record(body["password"]);
            if (fields_changed)
                return Reply::data(200, reset_project(config, project, store, directory, schema,
                                                      password ? &*password : nullptr));
            bool updated = false;
            if (password) {
                ProjectGate gate(directory, false);
                store.begin();
                updated = set_project_password(store, *password);
                if (!directory.current())
                    throw Error(409, "project_changed",
                                "Project changed during configuration update");
                store.commit();
            }
            return Reply::data(
                200, project_response(project, schema,
                                      {{"result", updated ? "updated" : "unchanged"},
                                       {"authorization", authorization_info(store, project)}}));
        }
        if (path.size() == 4 && method == "DELETE") {
            keys(body_json(request), {});
            PausedImports pause(config, project);
            ProjectGate gate(directory, true);
            if (!directory.current())
                throw Error(404, "project_not_found", "Project was removed or replaced");
            const auto ticket = config.runtime->advance();
            fs::rename(project_directory(config.root, project),
                       config.root / "projects" / (".deleted-" + store.identity()));
            prune_queue_snapshots(config.root);
            sync_directory(config.root / "projects");
            config.runtime->publish(ticket);
            return Reply::data(200, {{"name", project}, {"deleted", true}});
        }
        if (path.size() >= 5 && path[4] == "dictionary") {
            require(path.size() == 5 ||
                        (path.size() == 6 && path[5] == "active" && method == "GET"),
                    "Invalid dictionary path");
            guard = std::make_unique<ProjectGate>(directory, false);
            const auto active = store.primary(project)["layout"].value("dictionary", std::string());
            if (method == "PUT" || method == "DELETE") {
                require(path.size() == 5, "Invalid dictionary write path");
                auto body = body_json(request);
                keys(body, method == "PUT" ? std::initializer_list<const char *>{"text"}
                                           : std::initializer_list<const char *>{});
                update_dictionary(store, directory, project_directory(config.root, project),
                                  method == "DELETE" ? "" : str(body, "text"));
            } else
                require(method == "GET", "Unsupported dictionary method");
            auto reply = Reply::data(200, dictionary_info(directory, active, path.size() == 6));
            if (method == "GET")
                reply.scope =
                    ensure_query_current(config, project, project_instance, store.project(project));
            return reply;
        }
        if (path.size() == 5 && path[4] == "tokenize" && method == "POST") {
            const auto state = store.primary(project);
            auto reply =
                Reply::data(200, diagnose_tokens(project_directory(config.root, project),
                                                 state["layout"].value("dictionary", std::string()),
                                                 body_json(request)));
            reply.scope =
                ensure_query_current(config, project, project_instance, store.project(project));
            return reply;
        }
        if (path.size() >= 5 && path[4] == "synonyms") {
            require(path.size() <= 7, "Invalid synonym path");
            if (method == "GET" && path.size() <= 6) {
                auto options = path.size() == 6 ? json{{"source", synonym_term(path[5])}}
                                                : synonym_options(request);
                store.begin(false);
                auto schema = store.project(project);
                auto states = store.search_indexes(project);
                store.commit();
                std::vector<fs::path> paths;
                for (const auto &state : states)
                    paths.push_back(reader_lock_path(config.root, project, str(state, "name"),
                                                     state["active_generation"].get<int>()));
                IndexLease lease(std::move(paths));
                guard.reset();
                for (int attempt = 0; attempt < 2; ++attempt) {
                    try {
                        auto reply =
                            read_synonyms(config.root, project, states, options,
                                          options.value("format", std::string()) == "text");
                        reply.scope =
                            ensure_query_current(config, project, project_instance, schema);
                        return reply;
                    } catch (const Xapian::DatabaseModifiedError &) {
                        if (attempt)
                            throw;
                    }
                }
            }
            require(request.path.find('?') == std::string::npos,
                    "List parameters apply only to GET");
            const auto body = body_json(request);
            json operation;
            if (path.size() == 5 && (method == "POST" || method == "PUT")) {
                if (method == "PUT")
                    keys(body, {"synonyms"});
                else
                    keys(body, {"synonyms", "action"});
                require(body.contains("synonyms"), "synonyms is required");
                auto action = method == "PUT" ? std::string("replace")
                                              : body.value("action", std::string("add"));
                require(method == "PUT" || action == "add" || action == "set" || action == "remove",
                        "Invalid synonym action");
                operation = {{"action", action == "remove" ? "subtract" : action},
                             {"synonyms", synonym_table(body["synonyms"])}};
            } else if (path.size() == 6 && method == "PUT") {
                keys(body, {"synonyms"});
                require(body.contains("synonyms"), "synonyms is required");
                operation = {
                    {"action", "set"},
                    {"synonyms", synonym_table(json{{synonym_term(path[5]), body["synonyms"]}})}};
            } else if (method == "DELETE") {
                keys(body, {});
                operation = {{"action", path.size() == 5 ? "clear" : "remove"}};
                if (path.size() >= 6)
                    operation["source"] = synonym_term(path[5]);
                if (path.size() == 7)
                    operation["target"] = synonym_term(path[6]);
            } else
                throw Error(404, "route_not_found", "Route or method not found");
            store.begin();
            const auto state = store.primary(project);
            writable(state);
            auto sequence =
                store.enqueue(project, str(state, "name"), state["active_generation"].get<int>(),
                              "synonyms", operation, json::object());
            store.commit();
            return accepted(sequence);
        }
        if (path.size() == 6 && path[4] == "candidates") {
            if (method == "GET" && path[5] == "status")
                return Reply::data(200, candidate_status(store, config));
            if (method == "POST" && path[5] == "refresh") {
                const auto body = body_json(request);
                keys(body, {"kind"});
                const auto kind = body.value("kind", std::string("full"));
                require(kind == "full" || kind == "incremental", "Unknown candidate refresh kind");
                guard = std::make_unique<ProjectGate>(directory, false);
                store.begin();
                request_candidate_refresh(store, kind);
                store.commit();
                return Reply::data(202, {{"scheduled", true}, {"kind", kind}});
            }
        }
        if (path.size() == 5 && method == "POST" &&
            (path[4] == "suggest" || path[4] == "related" || path[4] == "correct")) {
            const auto body = body_json(request);
            store.begin(false);
            const auto schema = store.project(project);
            const auto business = store.search_indexes(project);
            json logs = json::array();
            auto exists = store.sql("SELECT 1 FROM databases WHERE name='log'");
            if (exists.step())
                logs.push_back(store.database(project, "log"));
            store.commit();
            std::vector<fs::path> paths;
            for (const auto &states : {business, logs})
                for (const auto &state : states)
                    paths.push_back(reader_lock_path(config.root, project, str(state, "name"),
                                                     state["active_generation"].get<int>()));
            IndexLease lease(std::move(paths));
            guard.reset();
            for (int attempt = 0; attempt < 2; ++attempt) {
                try {
                    auto reply = Reply::data(200, search_auxiliary(config.root, project, schema,
                                                                   business, logs, path[4], body));
                    reply.scope = ensure_query_current(config, project, project_instance, schema);
                    return reply;
                } catch (const Xapian::DatabaseModifiedError &) {
                    if (attempt)
                        throw;
                }
            }
        }
        if (path.size() == 6 && path[4] == "hot" && path[5] == "rules") {
            if (method == "PUT")
                return Reply::data(200, replace_hot_rules(store, directory, body_json(request)));
            require(method == "GET", "Expected GET or PUT for hot search rules");
            auto reply = Reply::data(200, read_hot_rules(store));
            reply.scope =
                ensure_query_current(config, project, project_instance, store.project(project));
            return reply;
        }
        if (path.size() == 5 && path[4] == "hot" && method == "POST") {
            auto reply =
                Reply::data(200, read_hot_searches(config, project, store, body_json(request)));
            reply.scope =
                ensure_query_current(config, project, project_instance, store.project(project));
            return reply;
        }
        if (path.size() == 5 && path[4] == "search" && method == "POST") {
            auto body = body_json(request);
            keys(body, {"query", "limit", "offset", "extras", "sort", "synonyms", "synonym_weight",
                        "collapse", "facets", "default_op", "sort_mode", "match_info",
                        "diagnostics", "snippets", "weighting", "cutoff"});
            store.begin(false);
            auto schema = store.project(project);
            auto selected = store.search_indexes(project);
            store.commit();
            std::vector<fs::path> paths;
            for (const auto &db : selected)
                paths.push_back(reader_lock_path(config.root, project,
                                                 db["name"].get<std::string>(),
                                                 db["active_generation"].get<int>()));
            IndexLease lease(std::move(paths));
            guard.reset();
            for (int attempt = 0; attempt < 2; ++attempt) {
                try {
                    std::string log_text;
                    auto result = search(config.root, project, schema, selected, body, &log_text);
                    auto reply = Reply::data(200, result);
                    reply.scope = ensure_query_current(config, project, project_instance, schema);
                    if (!log_text.empty())
                        reply.search_log = {{"project", project},
                                            {"identity", project_instance},
                                            {"text", log_text}};
                    return reply;
                } catch (const Xapian::DatabaseModifiedError &) {
                    if (attempt)
                        throw;
                }
            }
        }
        if (path.size() == 5 && path[4] == "diagnostics" && method == "GET") {
            store.begin(false);
            auto data = project_diagnostics(config, project, directory, store);
            auto scope = reply_scope(config, project, directory, store);
            store.commit();
            auto reply = Reply::data(200, data);
            reply.scope = std::move(scope);
            return reply;
        }
        if (path.size() == 5 && path[4] == "status" && method == "GET") {
            store.begin(false);
            store.project(project);
            auto status = store.project_status(project, config);
            store.commit();
            return Reply::data(200, status);
        }
        if (path.size() == 5 && path[4] == "flush" && method == "POST") {
            keys(body_json(request), {});
            store.begin();
            const auto db = store.primary(project);
            writable(db);
            const auto sequence = db["accepted"].get<std::int64_t>();
            const bool pending = sequence > db["applied"].get<std::int64_t>();
            if (pending) {
                auto mark = store.sql("INSERT OR REPLACE INTO metadata(key,value) VALUES(?,?)");
                mark.bind(1, "flush." + str(db, "name")).bind(2, sequence).step();
            }
            store.commit();
            if (pending && config.wake_importers)
                config.wake_importers();
            return accepted(sequence);
        }
        if (path.size() < 5 ||
            (path[4] != "retry" && path[4] != "rebuild" && path[4] != "documents"))
            throw Error(404, "route_not_found", "Route not found");
        store.project(project);
        const auto name = store.primary(project)["name"].get<std::string>();
        if (path.size() == 5 && path[4] == "retry" && method == "POST") {
            keys(body_json(request), {});
            store.begin();
            store.database(project, name);
            auto s = store.sql(
                "UPDATE databases SET error='',retry_epoch=retry_epoch+1,writer_nonce='' WHERE "
                "project=? AND role!='retired'");
            s.bind(1, project).step();
            store.commit();
            return Reply::data(202, {{"retry_scheduled", true}});
        }
        if (path.size() == 5 && path[4] == "rebuild" && method == "POST") {
            auto body = body_json(request);
            keys(body, {"action"});
            auto action = str(body, "action");
            require(action == "begin" || action == "finish" || action == "cancel" ||
                        action == "reset",
                    "Unknown rebuild action");
            if (action == "reset") {
                guard.reset();
                return Reply::data(
                    200, reset_project(config, project, store, directory, store.project(project)));
            }
            guard = std::make_unique<ProjectGate>(directory, false);
            store.begin();
            auto schema = store.project(project);
            auto db = store.database(project, name);
            writable(db);
            int generation = db["write_generation"].get<int>();
            std::string kind;
            if (action == "begin") {
                if (db["mode"] != "normal")
                    throw Error(409, "rebuilding", "Project is already rebuilding");
                generation = db["next_generation"].get<int>();
                directory.touch("reader." + name + ".g" + std::to_string(generation) + ".lock");
                auto s = store.sql("UPDATE databases SET "
                                   "write_generation=?,next_generation=next_generation+1,mode='"
                                   "rebuilding' WHERE project=? AND name=?");
                s.bind(1, generation).bind(2, project).bind(3, name).step();
                auto layout = db["layout"];
                layout["rebuild"] = {
                    {"generation", generation},
                    {"id", store.new_id()},
                    {"dictionary",
                     freeze_dictionary(store, directory, project_directory(config.root, project),
                                       layout.value("dictionary", std::string()))}};
                save_layout(store, project, name, layout);
                kind = "init";
            } else {
                if (db["mode"] != "rebuilding")
                    throw Error(409, "not_rebuilding", "Project is not accepting rebuild data");
                if (action == "finish") {
                    auto s = store.sql(
                        "UPDATE databases SET mode='finishing' WHERE project=? AND name=?");
                    s.bind(1, project).bind(2, name).step();
                    kind = "publish";
                } else {
                    auto s = store.sql(
                        "UPDATE databases SET write_generation=active_generation,mode='canceling' "
                        "WHERE project=? AND name=?");
                    s.bind(1, project).bind(2, name).step();
                    kind = "cancel";
                }
            }
            auto seq = store.enqueue(project, name, generation, kind, json::object(), schema);
            store.commit();
            return accepted(seq);
        }
        const bool single =
            path.size() == 6 && path[4] == "documents" && (method == "PUT" || method == "DELETE");
        const bool batch =
            path.size() == 5 && path[4] == "documents" && (method == "POST" || method == "DELETE");
        if (single || batch) {
            auto body = body_json(request);
            store.begin();
            auto schema = store.project(project);
            auto db = store.database(project, name);
            writable(db);
            json payload = json::array();
            std::string kind = "upsert";
            if (method == "DELETE" && !single) {
                keys(body, {"ids", "field", "terms"});
                const bool by_id = body.contains("ids");
                require(by_id ? !body.contains("field") && !body.contains("terms")
                              : body.contains("field") && body.contains("terms"),
                        "Specify either ids or field and terms");
                const auto &values = body[by_id ? "ids" : "terms"];
                require(values.is_array() && !values.empty() && values.size() <= 500,
                        "Deletion requires an array of 1..500 strings");
                auto plan = field_plan(schema);
                const Field *field = by_id ? nullptr : &plan->at(str(body, "field"));
                require(!field || field->self(), "Term deletion requires index_field=true");
                std::set<std::string> unique;
                for (const auto &value : values) {
                    require(value.is_string(), "Deletion selectors must be strings");
                    auto text = value.get<std::string>();
                    if (by_id || field->primary())
                        valid_id(text);
                    else
                        valid_literal_term(text);
                    if (!by_id)
                        text = field->primary()
                                   ? key_term(text)
                                   : prefix(field->vno) + Xapian::Unicode::tolower(text);
                    if (unique.insert(text).second)
                        payload.push_back(std::move(text));
                }
                kind = by_id ? "delete_ids" : "delete_terms";
            } else if (method == "DELETE") {
                keys(body, {});
                valid_id(path[5]);
                payload = {{"id", path[5]}};
                kind = "delete";
            } else if (single)
                payload.push_back(encode_document(path[5], body, schema));
            else {
                if (body.is_object())
                    body = json::array({body});
                require(body.is_array() && !body.empty() && body.size() <= 500,
                        "Expected a document object or an array of 1..500 documents");
                for (const auto &document : body) {
                    object(document);
                    payload.push_back(encode_document(
                        str(document, field_plan(schema)->fields.front().name), document, schema));
                }
            }
            auto seq = store.enqueue(project, name, db["write_generation"].get<int>(), kind,
                                     payload, schema);
            store.commit();
            return accepted(seq);
        }
        if (path.size() == 6 && path[4] == "documents" && method == "GET") {
            store.begin(false);
            auto schema = store.project(project);
            auto indexes = store.search_indexes(project);
            store.commit();
            valid_id(path[5]);
            std::vector<fs::path> paths;
            for (const auto &index : indexes)
                paths.push_back(reader_lock_path(config.root, project,
                                                 index["name"].get<std::string>(),
                                                 index["active_generation"].get<int>()));
            IndexLease lease(std::move(paths));
            guard.reset();
            auto result = read_document(config.root, project, schema, indexes, path[5]);
            auto reply = Reply::data(200, result);
            reply.scope = ensure_query_current(config, project, project_instance, schema);
            return reply;
        }
        throw Error(404, "route_not_found", "Route or method not found");
    } catch (const json::exception &e) {
        return failure(Error(400, "invalid_json", e.what()));
    } catch (const Xapian::QueryParserError &e) {
        return failure(Error(400, "invalid_query", e.get_msg()));
    } catch (const Xapian::Error &e) {
        std::cerr << "xapian: " << e.get_description() << '\n';
        return failure(Error(503, "index_unavailable", "Index temporarily unavailable"));
    } catch (const std::exception &e) {
        if (!dynamic_cast<const Error *>(&e))
            std::cerr << "request: " << e.what() << '\n';
        return failure(e);
    }
}
} // namespace xs
