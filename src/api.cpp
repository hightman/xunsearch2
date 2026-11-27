#include "storage.hpp"
#include "resources.hpp"
#include "ipc.hpp"
#include <event2/http.h>
#include <xapian.h>
#include <shared_mutex>
#include <set>
#include <iostream>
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
        throw Error(503, "importer_failed", "Database importer failed; inspect status and retry");
    if (db["mode"] == "canceling")
        throw Error(409, "canceling", "Database rebuild is being canceled");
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
        if (config.coordinator && !query &&
            !(path.size() == 7 && path[4] == "databases" && path[6] == "rebuild"))
            guard.unlock();
        const auto &method = request.method;
        if (method == "GET" && path.empty())
            return {200, http_help, "text/html; charset=utf-8"};
        if (method == "GET" && path == std::vector<std::string>{"docs"})
            return {200, http_help, "text/html; charset=utf-8"};
        if (method == "GET" && path == std::vector<std::string>{"openapi.json"})
            return {200, openapi_json, "application/json; charset=utf-8"};
        if (method == "GET" && path == std::vector<std::string>{"health", "live"})
            return Reply::data(200, {{"status", "live"}});
        Store store(config.root, false, !config.coordinator);
        if (method == "GET" && path == std::vector<std::string>{"health", "ready"}) {
            auto s = store.sql("SELECT count(*) FROM databases WHERE error!=''");
            s.step();
            auto failures = s.number(0);
            return Reply::data(failures ? 503 : 200, {{"status", failures ? "degraded" : "ready"},
                                                      {"failed_databases", failures}});
        }
        require(path.size() >= 3 && path[0] == "api" && path[1] == "v1" && path[2] == "projects",
                "Unknown API path");
        if (path.size() == 3 && method == "GET") {
            auto s = store.sql("SELECT name FROM projects ORDER BY name");
            json names = json::array();
            while (s.step())
                names.push_back(s.text(0));
            return Reply::data(200, {{"projects", names}});
        }
        require(path.size() >= 4, "Project name is required");
        auto project = path[3];
        valid_name(project);
        if (path.size() == 4 && method == "PUT") {
            auto body = body_json(request);
            keys(body, {"fields"});
            require(body.contains("fields"), "fields is required");
            json schema = {{"revision", 1}, {"fields", make_fields(body["fields"])}};
            store.begin();
            auto exists = store.sql("SELECT 1 FROM projects WHERE name=?");
            exists.bind(1, project);
            if (exists.step())
                throw Error(409, "project_exists", "Project already exists; use PATCH schema");
            auto p = store.sql("INSERT INTO projects(name,schema) VALUES(?,?)");
            p.bind(1, project).bind(2, schema.dump()).step();
            auto db = store.sql("INSERT INTO databases(project,name) VALUES(?,'default')");
            db.bind(1, project).step();
            store.enqueue(project, "default", 1, "init", json::object(), schema);
            store.commit();
            return Reply::data(
                201, {{"name", project}, {"schema", schema}, {"default_database", "default"}});
        }
        if (path.size() == 4 && method == "GET") {
            store.begin(false);
            auto schema = store.project(project);
            auto databases = store.databases(project);
            store.commit();
            return Reply::data(200,
                               {{"name", project}, {"schema", schema}, {"databases", databases}});
        }
        if (path.size() == 5 && path[4] == "schema") {
            if (method == "GET")
                return Reply::data(200, store.project(project));
            if (method == "PATCH") {
                auto body = body_json(request);
                keys(body, {"add", "rename"});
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
                        valid_name(it.value().get<std::string>());
                    }
                    for (auto &f : schema["fields"]) {
                        auto name = f["name"].get<std::string>();
                        if (body["rename"].contains(name))
                            f["name"] = body["rename"][name];
                    }
                }
                if (body.contains("add")) {
                    auto fields = make_fields(body["add"]);
                    require(schema["fields"].size() + fields.size() <= 255,
                            "Field slot limit reached");
                    for (auto &field : fields) {
                        field["slot"] = schema["fields"].size();
                        schema["fields"].push_back(field);
                    }
                }
                std::set<std::string> names;
                for (const auto &field : schema["fields"])
                    require(names.insert(field["name"].get<std::string>()).second,
                            "Duplicate field name");
                schema["revision"] = schema["revision"].get<std::int64_t>() + 1;
                auto update = store.sql("UPDATE projects SET schema=? WHERE name=?");
                update.bind(1, schema.dump()).bind(2, project).step();
                store.commit();
                return Reply::data(200, schema);
            }
            if (method == "PUT" || method == "DELETE")
                throw Error(409, "rebuild_required",
                            "Type changes and field removal require schema-aware rebuilds, not "
                            "implemented in this preview");
        }
        if (path.size() == 5 && path[4] == "search" && method == "POST") {
            auto body = body_json(request);
            object(body);
            store.begin(false);
            auto schema = store.project(project);
            auto databases = store.databases(project);
            store.commit();
            json selected = json::array();
            if (body.contains("databases")) {
                require(body["databases"].is_array() && !body["databases"].empty() &&
                            body["databases"].size() <= 32,
                        "databases must contain 1..32 names");
                std::set<std::string> seen;
                for (const auto &name : body["databases"]) {
                    require(name.is_string(), "Database name must be a string");
                    auto n = name.get<std::string>();
                    valid_name(n);
                    require(seen.insert(n).second, "Duplicate database name");
                    bool found = false;
                    for (const auto &db : databases)
                        if (db["name"] == name) {
                            selected.push_back(db);
                            found = true;
                            break;
                        }
                    if (!found)
                        throw Error(404, "database_not_found", "Unknown database: " + n);
                }
            } else {
                for (const auto &db : databases)
                    if (db["name"] == "default")
                        selected.push_back(db);
            }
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
        if (path.size() == 5 && path[4] == "databases" && method == "GET") {
            store.project(project);
            return Reply::data(200, {{"databases", store.databases(project)}});
        }
        require(path.size() >= 6 && path[4] == "databases", "Unknown API path");
        auto name = path[5];
        valid_name(name);
        if (path.size() == 6 && method == "PUT") {
            keys(body_json(request), {});
            store.begin();
            auto schema = store.project(project);
            auto check = store.sql("SELECT 1 FROM databases WHERE project=? AND name=?");
            check.bind(1, project).bind(2, name);
            if (check.step())
                throw Error(409, "database_exists", "Database already exists");
            auto s = store.sql("INSERT INTO databases(project,name) VALUES(?,?)");
            s.bind(1, project).bind(2, name).step();
            store.enqueue(project, name, 1, "init", json::object(), schema);
            store.commit();
            return Reply::data(201, {{"name", name}});
        }
        if (path.size() == 6 && method == "GET")
            return Reply::data(200, store.database(project, name));
        if (path.size() == 7 && path[6] == "retry" && method == "POST") {
            keys(body_json(request), {});
            store.begin();
            store.database(project, name);
            auto s = store.sql("UPDATE databases SET error='',retry_epoch=retry_epoch+1 WHERE "
                               "project=? AND name=?");
            s.bind(1, project).bind(2, name).step();
            store.commit();
            return Reply::data(202, {{"retry_scheduled", true}});
        }
        if (path.size() == 7 && path[6] == "rebuild" && method == "POST") {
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
                    throw Error(409, "rebuilding", "Database is already rebuilding");
                generation = db["next_generation"].get<int>();
                auto s = store.sql("UPDATE databases SET "
                                   "write_generation=?,next_generation=next_generation+1,mode='"
                                   "rebuilding' WHERE project=? AND name=?");
                s.bind(1, generation).bind(2, project).bind(3, name).step();
                kind = "init";
            } else {
                if (db["mode"] != "rebuilding")
                    throw Error(409, "not_rebuilding", "Database is not accepting rebuild data");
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
            path.size() == 8 && path[6] == "documents" && (method == "PUT" || method == "DELETE");
        const bool batch = path.size() == 7 && path[6] == "documents:batch" && method == "POST";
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
                encode_document(path[7], json::object(), schema);
                payload = {{"id", path[7]}};
                kind = "delete";
            } else if (single)
                payload.push_back(encode_document(path[7], body, schema));
            else {
                keys(body, {"documents"});
                require(body.contains("documents") && body["documents"].is_array() &&
                            !body["documents"].empty() && body["documents"].size() <= 500,
                        "documents must contain 1..500 entries");
                for (const auto &document : body["documents"]) {
                    keys(document, {"id", "fields"});
                    require(document.contains("fields"), "fields is required");
                    payload.push_back(
                        encode_document(str(document, "id"), document["fields"], schema));
                }
            }
            auto seq = store.enqueue(project, name, db["write_generation"].get<int>(), kind,
                                     payload, schema);
            store.commit();
            return accepted(seq);
        }
        if (path.size() == 8 && path[6] == "documents" && method == "GET") {
            store.begin(false);
            auto schema = store.project(project);
            auto db = store.database(project, name);
            store.commit();
            encode_document(path[7], json::object(), schema);
            auto dbpath =
                database_path(config.root, project, name, db["active_generation"].get<int>());
            IndexLease lease({dbpath});
            guard.unlock();
            if (!fs::exists(dbpath / "iamglass"))
                throw Error(404, "document_not_found", "Document not found");
            Xapian::Database index(dbpath.string());
            auto docs = index.postlist_begin("Q" + path[7]);
            if (docs == index.postlist_end("Q" + path[7]))
                throw Error(404, "document_not_found", "Document not found");
            auto data = json::parse(index.get_document(*docs).get_data());
            json fields = json::object();
            for (const auto &f : schema["fields"]) {
                auto slot = std::to_string(f["slot"].get<int>());
                if (data["values"].contains(slot))
                    fields[f["name"].get<std::string>()] = data["values"][slot];
            }
            return Reply::data(200, {{"id", path[7]}, {"database", name}, {"fields", fields}});
        }
        throw Error(404, "route_not_found", "Route or method not available in this preview");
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
