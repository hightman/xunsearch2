#include "storage.hpp"
#include <cctype>
#include <mutex>
#include <map>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
namespace xs {
namespace {
int lock_file(const fs::path &path, int operation) {
    int fd = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0)
        throw std::runtime_error("Cannot open generation lock");
    while (flock(fd, operation) < 0) {
        if (errno == EINTR)
            continue;
        close(fd);
        throw std::runtime_error("Cannot acquire generation lock");
    }
    return fd;
}
fs::path reader_lock(const fs::path &path) {
    auto db = path.parent_path();
    auto project = db.parent_path();
    auto root = project.parent_path().parent_path();
    return root / "leases" /
           (project.filename().string() + "." + db.filename().string() + "." +
            path.filename().string() + ".lock");
}
[[noreturn]] void sql_error(sqlite3 *db) {
    int code = sqlite3_errcode(db);
    if (code == SQLITE_BUSY || code == SQLITE_LOCKED)
        throw Error(503, "storage_busy", "Metadata store is busy; retry later");
    if (code == SQLITE_FULL)
        throw Error(507, "storage_full", "Insufficient storage; request was not accepted");
    if (code == SQLITE_IOERR || code == SQLITE_READONLY)
        throw Error(503, "storage_io_error", "Metadata storage is unavailable");
    throw std::runtime_error(std::string("SQLite: ") + sqlite3_errmsg(db));
}
} // namespace
GenerationGate::GenerationGate(const fs::path &root, bool exclusive)
    : fd_(lock_file(root / "generation.lock", exclusive ? LOCK_EX : LOCK_SH)) {
}
GenerationGate::~GenerationGate() {
    unlock();
}
void GenerationGate::unlock() {
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
}
IndexLease::IndexLease(std::vector<fs::path> paths) {
    try {
        for (const auto &path : paths)
            locks_.push_back(lock_file(reader_lock(path), LOCK_SH));
    } catch (...) {
        for (int fd : locks_)
            close(fd);
        throw;
    }
}
IndexLease::~IndexLease() {
    for (int fd : locks_)
        close(fd);
}
bool index_in_use(const fs::path &path) {
    int fd = open(reader_lock(path).c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0)
        throw std::runtime_error("Cannot inspect index readers");
    int result;
    do {
        result = flock(fd, LOCK_EX | LOCK_NB);
    } while (result < 0 && errno == EINTR);
    int saved = errno;
    close(fd);
    if (result < 0 && saved != EWOULDBLOCK && saved != EAGAIN)
        throw std::runtime_error("Cannot inspect index readers");
    if (result == 0)
        fs::remove(reader_lock(path)); // Caller holds the exclusive generation gate.
    return result != 0;
}
Statement::Statement(sqlite3 *db, const char *sql) {
    if (sqlite3_prepare_v2(db, sql, -1, &stmt_, nullptr) != SQLITE_OK)
        sql_error(db);
}
Statement::~Statement() {
    sqlite3_finalize(stmt_);
}
Statement &Statement::bind(int i, const std::string &v) {
    if (sqlite3_bind_text(stmt_, i, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT) !=
        SQLITE_OK)
        sql_error(sqlite3_db_handle(stmt_));
    return *this;
}
Statement &Statement::bind(int i, std::int64_t v) {
    if (sqlite3_bind_int64(stmt_, i, v) != SQLITE_OK)
        sql_error(sqlite3_db_handle(stmt_));
    return *this;
}
bool Statement::step() {
    int result = sqlite3_step(stmt_);
    if (result == SQLITE_ROW)
        return true;
    if (result == SQLITE_DONE)
        return false;
    sql_error(sqlite3_db_handle(stmt_));
}
std::string Statement::text(int i) const {
    auto *text = sqlite3_column_text(stmt_, i);
    return text ? std::string(reinterpret_cast<const char *>(text), sqlite3_column_bytes(stmt_, i))
                : "";
}
std::int64_t Statement::number(int i) const {
    return sqlite3_column_int64(stmt_, i);
}
Store::Store(const fs::path &root, bool initialize, bool readonly) {
    if (sqlite3_open_v2((root / "metadata.sqlite3").c_str(), &db_,
                        (readonly ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE) |
                            (initialize ? SQLITE_OPEN_CREATE : 0) | SQLITE_OPEN_NOMUTEX,
                        nullptr) != SQLITE_OK) {
        std::string message = db_ ? sqlite3_errmsg(db_) : "allocation failed";
        sqlite3_close(db_);
        db_ = nullptr;
        throw std::runtime_error("Cannot open metadata: " + message);
    }
    try {
        sqlite3_extended_result_codes(db_, 0);
        sqlite3_busy_timeout(db_, 1500);
        if (readonly)
            exec("PRAGMA query_only=ON;");
        else
            exec("PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL; PRAGMA fullfsync=ON; PRAGMA "
                 "checkpoint_fullfsync=ON;");
        if (initialize) {
            exec("PRAGMA journal_mode=WAL;");
            exec(R"SQL(
                CREATE TABLE IF NOT EXISTS projects(name TEXT PRIMARY KEY, schema TEXT NOT NULL);
                CREATE TABLE IF NOT EXISTS databases(
                    project TEXT NOT NULL REFERENCES projects(name), name TEXT NOT NULL,
                    active_generation INTEGER NOT NULL DEFAULT 1, write_generation INTEGER NOT NULL DEFAULT 1,
                    next_generation INTEGER NOT NULL DEFAULT 2, mode TEXT NOT NULL DEFAULT 'normal',
                    accepted INTEGER NOT NULL DEFAULT 0, applied INTEGER NOT NULL DEFAULT 0,
                    error TEXT NOT NULL DEFAULT '', retry_epoch INTEGER NOT NULL DEFAULT 0, role TEXT NOT NULL DEFAULT 'auxiliary', PRIMARY KEY(project,name));
                CREATE TABLE IF NOT EXISTS queue(
                    id INTEGER PRIMARY KEY AUTOINCREMENT, project TEXT NOT NULL, db TEXT NOT NULL,
                    generation INTEGER NOT NULL, kind TEXT NOT NULL, payload TEXT NOT NULL, schema TEXT NOT NULL,
                    FOREIGN KEY(project,db) REFERENCES databases(project,name));
                CREATE INDEX IF NOT EXISTS queue_by_database ON queue(project,db,id);
                CREATE TABLE IF NOT EXISTS queue_usage(singleton INTEGER PRIMARY KEY CHECK(singleton=1),count INTEGER NOT NULL,bytes INTEGER NOT NULL);
                INSERT OR IGNORE INTO queue_usage SELECT 1,count(*),coalesce(sum(length(CAST(payload AS BLOB))+length(CAST(schema AS BLOB))),0) FROM queue;
                CREATE TRIGGER IF NOT EXISTS queue_insert AFTER INSERT ON queue BEGIN
                    UPDATE queue_usage SET count=count+1,bytes=bytes+length(CAST(new.payload AS BLOB))+length(CAST(new.schema AS BLOB)) WHERE singleton=1;
                END;
                CREATE TRIGGER IF NOT EXISTS queue_delete AFTER DELETE ON queue BEGIN
                    UPDATE queue_usage SET count=count-1,bytes=bytes-length(CAST(old.payload AS BLOB))-length(CAST(old.schema AS BLOB)) WHERE singleton=1;
                END;
            )SQL");
            bool has_role = false;
            {
                auto columns = sql("PRAGMA table_info(databases)");
                while (columns.step())
                    if (columns.text(1) == "role")
                        has_role = true;
            }
            if (!has_role) {
                begin();
                exec("ALTER TABLE databases ADD COLUMN role TEXT NOT NULL DEFAULT 'auxiliary'");
                exec("UPDATE databases SET role=CASE WHEN name IN ('log','log_db') THEN 'log' ELSE "
                     "'archive' END");
                exec("UPDATE databases AS d SET role='primary' WHERE name=(SELECT e.name FROM "
                     "databases e WHERE e.project=d.project AND e.name IN ('default','db') ORDER "
                     "BY CASE e.name WHEN 'default' THEN 0 ELSE 1 END LIMIT 1)");
                commit();
            }
            exec("CREATE UNIQUE INDEX IF NOT EXISTS one_primary_per_project ON databases(project) "
                 "WHERE role='primary'");
        }
    } catch (...) {
        sqlite3_close(db_);
        db_ = nullptr;
        throw;
    }
}
Store::~Store() {
    if (db_) {
        if (transaction_)
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_close(db_);
    }
}
void Store::exec(const char *sql) {
    if (sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
        sql_error(db_);
}
void Store::begin(bool write) {
    exec(write ? "BEGIN IMMEDIATE" : "BEGIN");
    transaction_ = true;
}
void Store::commit() {
    exec("COMMIT");
    transaction_ = false;
}
json Store::project(const std::string &name) {
    auto s = sql("SELECT schema FROM projects WHERE name=?");
    s.bind(1, name);
    if (!s.step())
        throw Error(404, "project_not_found", "Project not found");
    return json::parse(s.text(0));
}
json Store::database(const std::string &project, const std::string &name) {
    auto s =
        sql("SELECT "
            "active_generation,write_generation,next_generation,mode,accepted,applied,error,role "
            "FROM databases WHERE project=? AND name=?");
    s.bind(1, project).bind(2, name);
    if (!s.step())
        throw Error(404, "database_not_found", "Database not found");
    return {{"name", name},
            {"active_generation", s.number(0)},
            {"write_generation", s.number(1)},
            {"next_generation", s.number(2)},
            {"mode", s.text(3)},
            {"accepted", s.number(4)},
            {"applied", s.number(5)},
            {"error", s.text(6)},
            {"role", s.text(7)}};
}
json Store::databases(const std::string &project) {
    auto s = sql("SELECT name FROM databases WHERE project=? ORDER BY name");
    s.bind(1, project);
    json result = json::array();
    while (s.step())
        result.push_back(database(project, s.text(0)));
    return result;
}
json Store::primary(const std::string &project) {
    auto s = sql("SELECT name FROM databases WHERE project=? AND role='primary'");
    s.bind(1, project);
    if (!s.step())
        throw Error(503, "project_index_unavailable", "Project index is not initialized");
    return database(project, s.text(0));
}
json Store::search_indexes(const std::string &project) {
    auto s = sql("SELECT name FROM databases WHERE project=? AND role IN ('primary','archive') "
                 "ORDER BY CASE role WHEN 'primary' THEN 0 ELSE 1 END,name");
    s.bind(1, project);
    json result = json::array();
    while (s.step())
        result.push_back(database(project, s.text(0)));
    return result;
}
json Store::project_status(const std::string &project) {
    auto main = primary(project);
    auto failed = sql("SELECT 1 FROM databases WHERE project=? AND role IN ('primary','archive') "
                      "AND error!='' LIMIT 1");
    failed.bind(1, project);
    return {
        {"mode", main["mode"]},
        {"accepted", main["accepted"]},
        {"applied", main["applied"]},
        {"error", failed.step() ? "Index processing failed; inspect server logs and retry" : ""}};
}
std::int64_t Store::enqueue(const std::string &project, const std::string &db, int generation,
                            const std::string &kind, const json &payload, const json &schema) {
    auto count = sql("SELECT count,bytes FROM queue_usage WHERE singleton=1");
    count.step();
    if (count.number(0) >= 10000)
        throw Error(503, "write_queue_full", "Persistent write queue is full");
    const auto data = payload.dump(), definition = schema.dump();
    if (count.number(1) + static_cast<std::int64_t>(data.size() + definition.size()) >
        64 * 1024 * 1024)
        throw Error(503, "write_queue_full", "Persistent write queue byte budget exceeded");
    auto s =
        sql("INSERT INTO queue(project,db,generation,kind,payload,schema) VALUES(?,?,?,?,?,?)");
    s.bind(1, project)
        .bind(2, db)
        .bind(3, generation)
        .bind(4, kind)
        .bind(5, data)
        .bind(6, definition)
        .step();
    auto id = sqlite3_last_insert_rowid(db_);
    auto update = sql("UPDATE databases SET accepted=? WHERE project=? AND name=?");
    update.bind(1, id).bind(2, project).bind(3, db).step();
    return id;
}
void valid_name(const std::string &name) {
    require(!name.empty() && name.size() <= 64, "Name must be 1..64 ASCII characters");
    for (unsigned char c : name)
        require((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_',
                "Name must use a-z, 0-9, - or _");
}
std::string prefix(unsigned slot) {
    require(slot < 255, "Field slot limit reached");
    std::string p(1, static_cast<char>('A' + (slot & 15)));
    if (slot >= 16)
        p += static_cast<char>('A' + ((slot >> 4) & 15));
    return p;
}
json make_fields(const json &fields) {
    require(fields.is_array() && fields.size() <= 255,
            "fields must be an array of at most 255 fields");
    json result = json::array();
    std::vector<std::string> names;
    for (const auto &f : fields) {
        keys(f, {"name", "type", "stored", "weight", "search"});
        auto name = str(f, "name"), type = str(f, "type");
        valid_name(name);
        require(std::find(names.begin(), names.end(), name) == names.end(),
                "Duplicate field: " + name);
        names.push_back(name);
        require(type == "text" || type == "keyword" || type == "integer" || type == "float" ||
                    type == "boolean",
                "Unsupported field type: " + type);
        require(name != "id" || type == "text" || type == "keyword",
                "The id field must have type text or keyword");
        require(!f.contains("stored") || f["stored"].is_boolean(), "stored must be boolean");
        require(!f.contains("search") || f["search"].is_boolean(), "search must be boolean");
        require(!f.contains("weight") ||
                    (f["weight"].is_number_integer() && f["weight"] >= 1 && f["weight"] <= 63),
                "weight must be 1..63");
        json item = f;
        item["slot"] = result.size();
        item["stored"] = f.value("stored", true);
        item["search"] = f.value("search", type == "text");
        item["weight"] = f.value("weight", 1);
        require(type == "text" || !item["search"].get<bool>(), "search=true requires a text field");
        result.push_back(item);
    }
    return result;
}
json encode_document(const std::string &id, const json &values, const json &schema) {
    require(!id.empty() && id.size() <= 180 && id.find('\0') == std::string::npos,
            "Document ID must contain 1..180 bytes without NUL");
    object(values);
    if (values.contains("id"))
        require(values["id"].is_string() && values["id"] == id,
                "Document id must be a string matching the URL ID");
    json fields = values;
    bool has_id_field = false;
    for (const auto &field : schema["fields"])
        if (field["name"] == "id")
            has_id_field = true;
    if (has_id_field)
        fields["id"] = id;
    else
        fields.erase("id");
    return {{"id", id}, {"values", encode_fields(fields, schema)}};
}
json encode_fields(const json &values, const json &schema) {
    object(values);
    json encoded = json::object();
    for (auto it = values.begin(); it != values.end(); ++it) {
        const json *field = nullptr;
        for (const auto &f : schema["fields"])
            if (f["name"] == it.key()) {
                field = &f;
                break;
            }
        require(field, "Unknown field: " + it.key());
        const auto &v = it.value();
        if (v.is_null())
            continue;
        auto type = (*field)["type"].get<std::string>();
        if (type == "text" || type == "keyword") {
            require(v.is_string(), "Expected string field: " + it.key());
            require(v.get_ref<const std::string &>().size() <= 256 * 1024 &&
                        v.get_ref<const std::string &>().find('\0') == std::string::npos,
                    "String too long or contains NUL");
            if (type == "keyword")
                require(v.get_ref<const std::string &>().size() <= 180,
                        "keyword exceeds 180 bytes");
        } else if (type == "integer") {
            require(v.is_number_integer() &&
                        (!v.is_number_unsigned() || v.get<std::uint64_t>() <= INT64_MAX),
                    "Expected signed 64-bit integer: " + it.key());
        } else if (type == "float")
            require(v.is_number() && std::isfinite(v.get<double>()),
                    "Expected finite number: " + it.key());
        else
            require(v.is_boolean(), "Expected boolean: " + it.key());
        encoded[std::to_string((*field)["slot"].get<int>())] = v;
    }
    return encoded;
}
fs::path database_path(const fs::path &root, const std::string &project, const std::string &db,
                       int generation) {
    return root / "projects" / project / db / ("g" + std::to_string(generation));
}
Reply failure(const std::exception &e) {
    const auto *error = dynamic_cast<const Error *>(&e);
    if (error)
        return Reply::data(error->status,
                           {{"error", {{"code", error->code}, {"message", error->what()}}}});
    return Reply::data(500, {{"error",
                              {{"code", "internal_error"},
                               {"message", "Internal server error; see server log"}}}});
}
} // namespace xs
