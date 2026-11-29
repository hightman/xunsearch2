#include "storage.hpp"
#include "resources.hpp"
#include "ipc.hpp"
#include "fields.hpp"
#include <event2/http.h>
#include <xapian.h>
#include <shared_mutex>
#include <set>
#include <iostream>
#include <fcntl.h>
#include <unistd.h>
#include <cstdlib>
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
    require(!has_query, "Use a JSON body rather than URL query parameters");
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
    return parts;
}
json body_json(const Request &request) {
    if (request.body.empty())
        return json::object();
    return json::parse(request.body, [](int depth, json::parse_event_t, json &) {
        require(depth <= 64, "JSON nesting exceeds 64 levels");
        return true;
    });
}
Reply accepted(std::int64_t seq) {
    return Reply::data(202, {{"accepted", true}, {"sequence", seq}});
}
void writable(const json &db) {
    if (db["error"] != "")
        throw Error(503, "importer_failed",
                    "Project index processing failed; inspect status and retry");
    if (db["mode"] == "canceling")
        throw Error(409, "canceling", "Project rebuild is being canceled");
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
               path[4] == "search";
    } catch (const std::exception &) {
        return false;
    }
}
Reply execute(const Config &config, const Request &request) {
    const bool query = is_query_request(request);
    if (!config.coordinator && !query) {
        try {
            return forward_request(config, request);
        } catch (const std::exception &e) {
            return failure(e);
        }
    }
    GenerationGate guard(config.root, false);
    try {
        auto path = split_path(request.path);
        if (config.coordinator && !query && !(path.size() == 5 && path[4] == "rebuild"))
            guard.unlock();
        const auto &method = request.method;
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
        if (method == "GET" && path == std::vector<std::string>{"health", "live"})
            return Reply::data(200, {{"status", "live"}});
        if (method == "GET" && path == std::vector<std::string>{"health", "ready"}) {
            std::int64_t failures = 0;
            for (const auto &name : list_projects(config.root)) {
                try {
                    Store project_store(project_directory(config.root, name), false, true);
                    project_store.project(name);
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
        if (path.size() == 4 && method == "PUT") {
            auto body = body_json(request);
            keys(body, {"fields"});
            require(body.contains("fields"), "fields is required");
            json schema = {{"format", 2}, {"revision", 1}, {"fields", make_fields(body["fields"])}};
            field_plan(schema);
            const auto destination = project_directory(config.root, project);
            if (fs::exists(fs::symlink_status(destination)))
                throw Error(409, "project_exists", "Project directory already exists");
            auto temporary = (config.root / "projects" / ".creating-XXXXXX").string();
            require(mkdtemp(temporary.data()) != nullptr, "Cannot prepare project directory");
            try {
                {
                    Store store(temporary, true);
                    store.begin();
                    auto record = store.sql("INSERT INTO projects(name,schema) VALUES(?,?)");
                    record.bind(1, project).bind(2, schema.dump()).step();
                    auto db = store.sql(
                        "INSERT INTO databases(project,name,role) VALUES(?,'db','primary')");
                    db.bind(1, project).step();
                    store.enqueue(project, "db", 1, "init", json::object(), schema);
                    store.commit();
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
            return Reply::data(201, {{"name", project}, {"schema", schema}});
        }
        ProjectDirectory directory(project_directory(config.root, project));
        Store store(project_directory(config.root, project), false, !config.coordinator);
        if (!directory.current())
            throw Error(404, "project_not_found", "Project was removed or replaced");
        if (path.size() == 4 && method == "GET") {
            store.begin(false);
            auto schema = store.project(project);
            auto status = store.project_status(project);
            store.commit();
            return Reply::data(
                200, {{"name", project}, {"schema", public_schema(schema)}, {"status", status}});
        }
        if (path.size() == 5 && path[4] == "schema") {
            if (method == "GET")
                return Reply::data(200, store.project(project));
            if (method == "PATCH") {
                auto body = body_json(request);
                keys(body, {"add", "rename", "update"});
                require(!body.empty(), "No schema changes requested");
                store.begin();
                auto schema = store.project(project);
                if (body.contains("rename")) {
                    object(body["rename"]);
                    std::set<std::string> old_names;
                    for (const auto &f : schema["fields"])
                        old_names.insert(f["name"].get<std::string>());
                    for (auto it = body["rename"].begin(); it != body["rename"].end(); ++it) {
                        require(old_names.count(it.key()), "Unknown field: " + it.key());
                        require(it.value().is_string(), "New field name must be a string");
                        valid_field_name(it.value().get<std::string>());
                    }
                    for (auto &f : schema["fields"]) {
                        auto name = f["name"].get<std::string>();
                        if (body["rename"].contains(name))
                            f["name"] = body["rename"][name];
                    }
                }
                if (body.contains("update")) {
                    object(body["update"]);
                    for (auto it = body["update"].begin(); it != body["update"].end(); ++it) {
                        keys(it.value(), {"type", "sortable", "index", "index_field", "tokenizer",
                                          "weight", "index_pos"});
                        bool found = false;
                        for (auto &field : schema["fields"])
                            if (field["name"] == it.key()) {
                                auto input = field;
                                input.erase("vno");
                                for (auto property = it.value().begin();
                                     property != it.value().end(); ++property)
                                    input[property.key()] = property.value();
                                auto candidate =
                                    normalize_field(input, field["vno"].get<unsigned>());
                                if (!same_field_behavior(field, candidate))
                                    throw Error(409, "rebuild_required",
                                                "Changing effective field behavior requires a "
                                                "schema-aware rebuild; not implemented yet");
                                field = std::move(candidate);
                                found = true;
                                break;
                            }
                        require(found, "Unknown field in update: " + it.key());
                    }
                }
                if (body.contains("add")) {
                    auto fields = make_fields(body["add"], schema["fields"].size(), false);
                    for (auto &field : fields)
                        schema["fields"].push_back(std::move(field));
                }
                std::set<std::string> names;
                for (const auto &field : schema["fields"])
                    require(names.insert(field["name"].get<std::string>()).second,
                            "Duplicate field name");
                schema["revision"] = schema["revision"].get<std::int64_t>() + 1;
                field_plan(schema);
                auto update = store.sql("UPDATE projects SET schema=? WHERE name=?");
                update.bind(1, schema.dump()).bind(2, project).step();
                store.commit();
                return Reply::data(200, schema);
            }
            if (method == "PUT" || method == "DELETE")
                throw Error(409, "rebuild_required",
                            "Type changes and field removal require schema-aware rebuilds, not "
                            "implemented yet");
        }
        if (path.size() == 5 && path[4] == "search" && method == "POST") {
            auto body = body_json(request);
            keys(body, {"query", "limit", "offset", "filters", "sort"});
            store.begin(false);
            auto schema = store.project(project);
            auto selected = store.search_indexes(project);
            store.commit();
            std::vector<fs::path> paths;
            for (const auto &db : selected)
                paths.push_back(database_path(config.root, project, db["name"].get<std::string>(),
                                              db["active_generation"].get<int>()));
            IndexLease lease(std::move(paths));
            guard.unlock();
            for (int attempt = 0; attempt < 2; ++attempt) {
                try {
                    return Reply::data(200, search(config.root, project, schema, selected, body));
                } catch (const Xapian::DatabaseModifiedError &) {
                    if (attempt)
                        throw;
                }
            }
        }
        if (path.size() == 5 && path[4] == "status" && method == "GET") {
            store.begin(false);
            store.project(project);
            auto status = store.project_status(project);
            store.commit();
            return Reply::data(200, status);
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
            auto s = store.sql("UPDATE databases SET error='',retry_epoch=retry_epoch+1 WHERE "
                               "project=? AND role!='retired'");
            s.bind(1, project).step();
            store.commit();
            return Reply::data(202, {{"retry_scheduled", true}});
        }
        if (path.size() == 5 && path[4] == "rebuild" && method == "POST") {
            auto body = body_json(request);
            keys(body, {"action"});
            auto action = str(body, "action");
            require(action == "begin" || action == "finish" || action == "cancel",
                    "Unknown rebuild action");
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
                auto s = store.sql("UPDATE databases SET "
                                   "write_generation=?,next_generation=next_generation+1,mode='"
                                   "rebuilding' WHERE project=? AND name=?");
                s.bind(1, generation).bind(2, project).bind(3, name).step();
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
        const bool batch = path.size() == 5 && path[4] == "documents" && method == "POST";
        if (single || batch) {
            auto body = body_json(request);
            store.begin();
            auto schema = store.project(project);
            auto db = store.database(project, name);
            writable(db);
            json payload = json::array();
            std::string kind = "upsert";
            if (method == "DELETE") {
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
                paths.push_back(database_path(config.root, project,
                                              index["name"].get<std::string>(),
                                              index["active_generation"].get<int>()));
            IndexLease lease(std::move(paths));
            guard.unlock();
            return Reply::data(200, read_document(config.root, project, schema, indexes, path[5]));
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
