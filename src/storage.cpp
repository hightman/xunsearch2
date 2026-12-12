#include "storage.hpp"
#include "runtime.hpp"
#include <cctype>
#include <mutex>
#include <map>
#include <set>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <sys/stat.h>
namespace xs {
namespace {
constexpr std::int64_t queue_count_limit = 10000, queue_byte_limit = 64 * 1024 * 1024;
using Usage = std::pair<std::int64_t, std::int64_t>;
std::string filesystem_token(const fs::path &path) {
    struct stat directory{}, metadata{};
    if (lstat(path.c_str(), &directory) || !S_ISDIR(directory.st_mode) ||
        lstat((path / "metadata.sqlite3").c_str(), &metadata) || !S_ISREG(metadata.st_mode))
        return "";
    return std::to_string(directory.st_dev) + ":" + std::to_string(directory.st_ino) + ":" +
           std::to_string(metadata.st_dev) + ":" + std::to_string(metadata.st_ino);
}
// Only the coordinator writer observes and reserves usage. Importers never insert
// into SQL queues. A failed transaction may over-reserve, never under-reserve.
// At most 128 read-only metadata descriptors pin file identities against inode
// reuse. Up to 32 of these entries also retain an idle read-only connection.
// No read transaction survives a budget check.
struct BudgetSnapshots {
    struct Pin {
        int fd = -1;
        ~Pin() {
            if (fd >= 0)
                close(fd);
        }
    };
    struct Entry {
        std::string token;
        Usage usage;
        std::shared_ptr<Pin> pin;
        std::uint64_t touched;
        std::shared_ptr<Store> reader;
    };
    std::mutex mutex;
    std::map<fs::path, Entry> entries;
    std::uint64_t clock = 0;
    void remember(const fs::path &path, const std::string &token, Usage value, bool reserve) {
        if (path.filename().string().front() == '.')
            return; // Unpublished project creation cannot consume the shared queue.
        value.first = std::min(value.first, queue_count_limit);
        value.second = std::min(value.second, queue_byte_limit);
        std::lock_guard<std::mutex> lock(mutex);
        auto found = entries.find(path);
        if (found == entries.end()) {
            for (auto it = entries.begin(); it != entries.end();)
                if (filesystem_token(it->first) != it->second.token)
                    it = entries.erase(it);
                else
                    ++it;
        }
        if (found != entries.end() && found->second.token == token) {
            if (reserve) {
                value.first = std::max(value.first, found->second.usage.first);
                value.second = std::max(value.second, found->second.usage.second);
            }
            found->second.usage = value;
            found->second.touched = ++clock;
            return;
        }
        auto pin = std::make_shared<Pin>();
        pin->fd = open((path / "metadata.sqlite3").c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        struct stat opened{}, named{};
        if (pin->fd < 0 || fstat(pin->fd, &opened) ||
            lstat((path / "metadata.sqlite3").c_str(), &named) || opened.st_dev != named.st_dev ||
            opened.st_ino != named.st_ino || filesystem_token(path) != token)
            return; // Normal accounting still works; fallback must remain unavailable.
        if (found == entries.end() && entries.size() >= 128) {
            auto oldest =
                std::min_element(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
                    return a.second.touched < b.second.touched;
                });
            entries.erase(oldest);
        }
        entries[path] = {token, value, std::move(pin), ++clock, nullptr};
    }
    Usage read(const fs::path &path) {
        const auto token = filesystem_token(path);
        std::shared_ptr<Store> reader;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = entries.find(path);
            if (it != entries.end() && it->second.token == token)
                reader = it->second.reader;
        }
        // Only the serialized coordinator writer uses these NOMUTEX connections.
        // Take a reference while pruning can run, but never hold the lock over SQL.
        if (reader)
            return reader->observe_queue_usage();
        reader = std::make_shared<Store>(path, false, true);
        auto usage = reader->observe_queue_usage();
        std::lock_guard<std::mutex> lock(mutex);
        auto it = entries.find(path);
        if (it != entries.end() && it->second.token == token &&
            std::count_if(entries.begin(), entries.end(),
                          [](const auto &pair) { return pair.second.reader != nullptr; }) < 32)
            it->second.reader = std::move(reader);
        return usage;
    }
    Usage known(const fs::path &path) {
        const auto token = filesystem_token(path);
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = entries.find(path);
        if (!token.empty() && found != entries.end() && found->second.token == token) {
            // Retry a failed read with a fresh connection on the next admission.
            found->second.reader.reset();
            found->second.touched = ++clock;
            return found->second.usage;
        }
        throw Error(503, "write_budget_unknown",
                    "A project's queue usage is unavailable; repair or remove its metadata");
    }
    void prune(const fs::path &parent, const std::set<fs::path> &live) {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = entries.begin(); it != entries.end();)
            if (it->first.parent_path() == parent && !live.count(it->first))
                it = entries.erase(it);
            else
                ++it;
    }
    void prune_stale(const fs::path &parent) {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = entries.begin(); it != entries.end();)
            if (it->first.parent_path() == parent &&
                filesystem_token(it->first) != it->second.token)
                it = entries.erase(it);
            else
                ++it;
    }
};
BudgetSnapshots &budget_snapshots() {
    static BudgetSnapshots snapshots;
    return snapshots;
}
int lock_file(const fs::path &path, int operation) {
    int fd = open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        throw Error(503, "project_index_unavailable", "Index reader lock is unavailable");
    while (flock(fd, operation) < 0) {
        if (errno == EINTR)
            continue;
        close(fd);
        throw std::runtime_error("Cannot acquire generation lock");
    }
    return fd;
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
void prune_queue_snapshots(const fs::path &root) {
    budget_snapshots().prune_stale(root / "projects");
}
fs::path project_directory(const fs::path &root, const std::string &project) {
    valid_name(project);
    return root / "projects" / project;
}
std::vector<std::string> list_projects(const fs::path &root) {
    std::vector<std::string> result;
    const auto directory = root / "projects";
    if (!fs::exists(directory))
        return result;
    for (const auto &entry : fs::directory_iterator(directory)) {
        const auto name = entry.path().filename().string();
        if (name.empty() || name[0] == '.' || entry.is_symlink() || !entry.is_directory())
            continue;
        try {
            valid_name(name);
        } catch (const Error &) {
            continue;
        }
        if (fs::is_regular_file(entry.path() / "metadata.sqlite3"))
            result.push_back(name);
    }
    std::sort(result.begin(), result.end());
    return result;
}
ProjectDirectory::ProjectDirectory(fs::path path) : path_(std::move(path)) {
    fd_ = open(path_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd_ < 0)
        throw Error(404, "project_not_found", "Project directory is unavailable");
    metadata_fd_ = openat(fd_, "metadata.sqlite3", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (metadata_fd_ < 0) {
        close(fd_);
        fd_ = -1;
        throw Error(404, "project_not_found", "Project metadata is unavailable");
    }
}
ProjectDirectory::~ProjectDirectory() {
    if (metadata_fd_ >= 0)
        close(metadata_fd_);
    if (fd_ >= 0)
        close(fd_);
}
bool ProjectDirectory::current() const {
    struct stat opened{}, named{}, metadata{}, current_metadata{};
    return fstat(fd_, &opened) == 0 && lstat(path_.c_str(), &named) == 0 &&
           S_ISDIR(named.st_mode) && opened.st_dev == named.st_dev &&
           opened.st_ino == named.st_ino && fstat(metadata_fd_, &metadata) == 0 &&
           fstatat(fd_, "metadata.sqlite3", &current_metadata, AT_SYMLINK_NOFOLLOW) == 0 &&
           S_ISREG(current_metadata.st_mode) && metadata.st_dev == current_metadata.st_dev &&
           metadata.st_ino == current_metadata.st_ino;
}
void ProjectDirectory::touch(const std::string &name) const {
    require(!name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos,
            "Invalid project file name");
    if (!current())
        throw Error(404, "project_not_found", "Project was removed or replaced");
    int fd = openat(fd_, name.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        throw std::runtime_error("Cannot prepare project lock file");
    const int synced = fsync(fd);
    close(fd);
    if (synced < 0 || fsync(fd_) < 0)
        throw std::runtime_error("Cannot sync project lock file");
}
int ProjectDirectory::open_publication() const {
    if (!current())
        throw Error(404, "project_not_found", "Project was removed or replaced");
    const int fd = openat(fd_, "publish.lock", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        throw Error(503, "project_index_unavailable", "Project publication lock is unavailable");
    return fd;
}
void ProjectDirectory::remove_file(const std::string &name) const {
    require(!name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos,
            "Invalid project file name");
    if (!current())
        throw Error(404, "project_not_found", "Project was removed or replaced");
    if (unlinkat(fd_, name.c_str(), 0) < 0 && errno != ENOENT)
        throw std::runtime_error("Cannot remove project runtime file");
    if (fsync(fd_) < 0)
        throw std::runtime_error("Cannot sync project runtime files");
}
std::optional<std::string> ProjectDirectory::read_file(const std::string &name,
                                                       std::size_t limit) const {
    require(!name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos,
            "Invalid project file name");
    if (!current())
        throw Error(404, "project_not_found", "Project was removed or replaced");
    int fd = openat(fd_, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT)
            return std::nullopt;
        throw Error(503, "project_file_unavailable", "Cannot open project file");
    }
    try {
        struct stat st{};
        require(fstat(fd, &st) == 0 && S_ISREG(st.st_mode), "Expected regular project file");
        require(st.st_size >= 0 && static_cast<std::uint64_t>(st.st_size) <= limit,
                "Project file exceeds size limit");
        std::string result;
        char buffer[8192];
        for (;;) {
            auto count = read(fd, buffer, sizeof buffer);
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0)
                throw std::runtime_error("Cannot read project file");
            if (!count)
                break;
            result.append(buffer, static_cast<std::size_t>(count));
            require(result.size() <= limit, "Project file exceeds size limit");
        }
        close(fd);
        fd = -1;
        if (!current())
            throw Error(404, "project_not_found", "Project was removed or replaced");
        return result;
    } catch (...) {
        if (fd >= 0)
            close(fd);
        throw;
    }
}
void ProjectDirectory::write_file(const std::string &name, const std::string &data) const {
    require(!name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos,
            "Invalid project file name");
    if (!current())
        throw Error(404, "project_not_found", "Project was removed or replaced");
    // A caller serializes project writes with the publication gate.
    const auto temporary = name + ".tmp";
    int fd =
        openat(fd_, temporary.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0 && errno == EEXIST) {
        if (unlinkat(fd_, temporary.c_str(), 0) < 0)
            throw std::runtime_error("Cannot clear project temporary file");
        fd = openat(fd_, temporary.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
                    0600);
    }
    if (fd < 0)
        throw std::runtime_error("Cannot create project temporary file");
    try {
        std::size_t offset = 0;
        while (offset < data.size()) {
            const auto count = write(fd, data.data() + offset, data.size() - offset);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                throw std::runtime_error("Cannot write project file");
            offset += static_cast<std::size_t>(count);
        }
        if (fsync(fd) < 0)
            throw std::runtime_error("Cannot sync project file");
        close(fd);
        fd = -1;
        if (!current())
            throw Error(404, "project_not_found", "Project was removed or replaced");
        if (renameat(fd_, temporary.c_str(), fd_, name.c_str()) < 0 || fsync(fd_) < 0)
            throw std::runtime_error("Cannot publish project file");
    } catch (...) {
        if (fd >= 0)
            close(fd);
        unlinkat(fd_, temporary.c_str(), 0);
        throw;
    }
}
void ProjectDirectory::enter() const {
    if (!current() || fchdir(fd_) != 0)
        throw Error(404, "project_not_found", "Project directory was removed or replaced");
}
ProjectGate::ProjectGate(const ProjectDirectory &directory, bool exclusive, bool blocking) {
    if (!directory.current())
        throw Error(404, "project_not_found", "Project was removed or replaced");
    fd_ = openat(directory.fd_, "publish.lock", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd_ < 0)
        throw Error(503, "project_index_unavailable", "Project publication lock is unavailable");
    const int operation = (exclusive ? LOCK_EX : LOCK_SH) | (blocking ? 0 : LOCK_NB);
    while (flock(fd_, operation) < 0) {
        if (errno == EINTR)
            continue;
        const int error = errno;
        unlock();
        if (!blocking && (error == EWOULDBLOCK || error == EAGAIN))
            return;
        throw std::runtime_error("Cannot acquire project publication lock");
    }
    if (!directory.current()) {
        unlock();
        throw Error(404, "project_not_found", "Project was removed or replaced");
    }
}
ProjectGate::~ProjectGate() {
    unlock();
}
void ProjectGate::unlock() {
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
}
IndexLease::IndexLease(std::vector<fs::path> paths) {
    try {
        for (const auto &path : paths)
            locks_.push_back(lock_file(path, LOCK_SH));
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
    int fd = open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 && errno == ENOENT)
        return false;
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
        fs::remove(path); // Caller holds the exclusive generation gate.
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
Store::Store(const fs::path &root, bool initialize, bool readonly)
    : directory_(fs::absolute(root)) {
    StageTimer timing(Runtime::metadata_open);
    const bool project = directory_.parent_path().filename() == "projects";
    if (project)
        directory_token_ = filesystem_token(directory_);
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
        if (!readonly) {
            // Readers open per request. Keep WAL sidecars across the last writer's
            // close so a concurrent read-only open cannot race their removal.
            int persist = 1;
            if (sqlite3_file_control(db_, "main", SQLITE_FCNTL_PERSIST_WAL, &persist) != SQLITE_OK)
                sql_error(db_);
        }
        if (readonly)
            exec("PRAGMA query_only=ON;");
        else
            exec("PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL; PRAGMA fullfsync=ON; PRAGMA "
                 "checkpoint_fullfsync=ON;");
        if (initialize) {
            exec("PRAGMA journal_mode=WAL;");
            exec(R"SQL(
                CREATE TABLE IF NOT EXISTS metadata(key TEXT PRIMARY KEY,value TEXT NOT NULL);
                INSERT OR IGNORE INTO metadata(key,value) VALUES('instance',lower(hex(randomblob(16))));
                CREATE TABLE IF NOT EXISTS projects(name TEXT PRIMARY KEY, schema TEXT NOT NULL);
                CREATE TABLE IF NOT EXISTS databases(
                    project TEXT NOT NULL REFERENCES projects(name), name TEXT NOT NULL,
                    active_generation INTEGER NOT NULL DEFAULT 1, write_generation INTEGER NOT NULL DEFAULT 1,
                    next_generation INTEGER NOT NULL DEFAULT 2, mode TEXT NOT NULL DEFAULT 'normal',
                    accepted INTEGER NOT NULL DEFAULT 0, applied INTEGER NOT NULL DEFAULT 0,
                    error TEXT NOT NULL DEFAULT '', retry_epoch INTEGER NOT NULL DEFAULT 0,
                    writer_nonce TEXT NOT NULL DEFAULT '', layout TEXT NOT NULL DEFAULT '{}',
                    role TEXT NOT NULL DEFAULT 'auxiliary', PRIMARY KEY(project,name));
                CREATE TABLE IF NOT EXISTS queue(
                    id INTEGER PRIMARY KEY AUTOINCREMENT, project TEXT NOT NULL, db TEXT NOT NULL,
                    generation INTEGER NOT NULL, kind TEXT NOT NULL, payload TEXT NOT NULL, schema TEXT NOT NULL,
                    documents INTEGER NOT NULL DEFAULT 0, created_ms INTEGER NOT NULL DEFAULT 0,
                    bytes INTEGER NOT NULL DEFAULT 0,
                    FOREIGN KEY(project,db) REFERENCES databases(project,name));
                CREATE INDEX IF NOT EXISTS queue_by_database ON queue(project,db,id);
                CREATE INDEX IF NOT EXISTS queue_pending ON queue(project,db,created_ms,documents,bytes,kind);
                CREATE TABLE IF NOT EXISTS queue_usage(singleton INTEGER PRIMARY KEY CHECK(singleton=1),count INTEGER NOT NULL,bytes INTEGER NOT NULL);
                INSERT OR IGNORE INTO queue_usage SELECT 1,count(*),coalesce(sum(length(CAST(payload AS BLOB))+length(CAST(schema AS BLOB))),0) FROM queue;
                CREATE TRIGGER IF NOT EXISTS queue_insert AFTER INSERT ON queue BEGIN
                    UPDATE queue_usage SET count=count+1,bytes=bytes+length(CAST(new.payload AS BLOB))+length(CAST(new.schema AS BLOB)) WHERE singleton=1;
                END;
                CREATE TRIGGER IF NOT EXISTS queue_delete AFTER DELETE ON queue BEGIN
                    UPDATE queue_usage SET count=count-1,bytes=bytes-length(CAST(old.payload AS BLOB))-length(CAST(old.schema AS BLOB)) WHERE singleton=1;
                END;
            )SQL");
            exec("CREATE UNIQUE INDEX IF NOT EXISTS one_primary_per_project ON databases(project) "
                 "WHERE role='primary'");
        }
        if (project) {
            const auto token = filesystem_token(directory_);
            if (token.empty() || (!directory_token_.empty() && directory_token_ != token))
                throw Error(409, "project_changed", "Project metadata was removed or replaced");
            directory_token_ = token;
        }
    } catch (...) {
        sqlite3_close(db_);
        db_ = nullptr;
        throw;
    }
}
Store::~Store() {
    StageTimer timing(Runtime::metadata_close);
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
    {
        StageTimer timing(Runtime::transaction_begin);
        exec(write ? "BEGIN IMMEDIATE" : "BEGIN");
    }
    transaction_ = true;
    write_transaction_ = write && !directory_token_.empty();
    if (write_transaction_) {
        committed_usage_ = queue_usage();
        remember_usage(committed_usage_);
    }
}
void Store::commit() {
    const auto usage = write_transaction_ ? queue_usage() : Usage{};
    {
        StageTimer timing(Runtime::transaction_commit);
        exec("COMMIT");
    }
    transaction_ = false;
    if (write_transaction_)
        budget_snapshots().remember(directory_, directory_token_, usage, false);
    write_transaction_ = false;
}
Usage Store::queue_usage() {
    auto usage =
        sql("SELECT count,bytes,typeof(count),typeof(bytes) FROM queue_usage WHERE singleton=1");
    if (!usage.step() || usage.text(2) != "integer" || usage.text(3) != "integer" ||
        usage.number(0) < 0 || usage.number(1) < 0)
        throw Error(503, "write_budget_unknown", "Project queue usage is invalid");
    return {std::min(usage.number(0), queue_count_limit),
            std::min(usage.number(1), queue_byte_limit)};
}
void Store::remember_usage(Usage usage, bool reserve) {
    if (directory_token_.empty())
        return;
    if (filesystem_token(directory_) != directory_token_)
        throw Error(409, "project_changed", "Project metadata was removed or replaced");
    budget_snapshots().remember(directory_, directory_token_, usage, reserve);
}
Usage Store::observe_queue_usage() {
    require(!transaction_, "Queue observation requires a committed view");
    auto usage = queue_usage();
    remember_usage(usage);
    return usage;
}
std::string Store::identity() {
    auto value = sql("SELECT value FROM metadata WHERE key='instance'");
    require(value.step(), "Project identity is missing");
    return value.text(0);
}
std::string Store::new_id() {
    auto value = sql("SELECT lower(hex(randomblob(16)))");
    require(value.step(), "Cannot allocate internal identity");
    return value.text(0);
}
json Store::project(const std::string &name) {
    auto s = sql("SELECT schema FROM projects WHERE name=?");
    s.bind(1, name);
    if (!s.step())
        throw Error(404, "project_not_found", "Project not found");
    auto schema = json::parse(s.text(0));
    if (schema.value("format", 0) != 2)
        throw Error(500, "invalid_schema", "Invalid project schema format");
    return schema;
}
json Store::database(const std::string &project, const std::string &name) {
    auto s = sql("SELECT "
                 "active_generation,write_generation,next_generation,mode,accepted,applied,error,"
                 "role,retry_epoch,writer_nonce,layout "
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
            {"role", s.text(7)},
            {"retry_epoch", s.number(8)},
            {"writer_nonce", s.text(9)},
            {"layout", json::parse(s.text(10))}};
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
    auto s = sql("SELECT name FROM databases WHERE project=? AND role='primary' "
                 "ORDER BY CASE role WHEN 'primary' THEN 0 ELSE 1 END,name");
    s.bind(1, project);
    json result = json::array();
    while (s.step())
        result.push_back(database(project, s.text(0)));
    return result;
}
json Store::project_status(const std::string &project, const Config &config) {
    const auto &policy = config.import_policy;
    auto main = primary(project);
    auto failed = sql("SELECT 1 FROM databases WHERE project=? AND role='primary' "
                      "AND error!='' LIMIT 1");
    failed.bind(1, project);
    const bool blocked = failed.step();
    auto waiting = pending(project, main["name"].get<std::string>());
    const auto now = wall_time_ms();
    const auto reason = import_reason(policy, waiting, now);
    auto age = [&](std::int64_t time) {
        return waiting.operations && now >= time ? now - time : 0;
    };
    json result = {
        {"mode", main["mode"]},
        {"accepted", main["accepted"]},
        {"applied", main["applied"]},
        {"error", blocked ? "Index processing failed; inspect server logs and retry" : ""},
        {"archive",
         {{"due", config.archive_due(main["layout"])},
          {"count", main["layout"].value("archive_count", std::int64_t(0))},
          {"realtime_documents", main["layout"].value("delta_documents", std::int64_t(0))},
          {"realtime_bytes", main["layout"].value("delta_bytes", std::int64_t(0))},
          {"limits", {{"documents", config.archive_documents}, {"bytes", config.archive_bytes}}}}},
        {"pending",
         {{"operations", waiting.operations},
          {"documents", waiting.documents},
          {"bytes", waiting.bytes},
          {"oldest_age_ms", age(waiting.oldest_ms)},
          {"idle_ms", age(waiting.newest_ms)}}},
        {"import_trigger",
         {{"eligible", !blocked && !reason.empty()},
          {"reason", blocked ? "blocked" : reason},
          {"limits",
           {{"documents", policy.documents},
            {"bytes", policy.bytes},
            {"idle_ms", policy.idle_ms},
            {"max_wait_ms", policy.max_wait_ms}}}}}};
    json logging = {{"created", false},
                    {"flush_seconds", config.log_flush_seconds},
                    {"retention_days", config.log_retention_days},
                    {"failed", false},
                    {"pending_batches", 0}};
    auto logs = sql("SELECT error FROM databases WHERE project=? AND name='log' AND role='log'");
    logs.bind(1, project);
    if (logs.step()) {
        logging["created"] = true;
        logging["failed"] = logs.text(0) != "";
        logging["pending_batches"] = pending(project, "log").operations;
    }
    result["search_log"] = logging;
    return result;
}
PendingImport Store::pending(const std::string &project, const std::string &db) {
    // Queue IDs are AUTOINCREMENT. The flush watermark survives importer restarts
    // and naturally expires when the last covered row is applied or reset.
    auto s = sql(
        "SELECT count(*),coalesce(sum(documents),0),"
        "coalesce(sum(bytes),0),"
        "coalesce(min(created_ms),0),coalesce(max(created_ms),0),"
        "coalesce(max(CASE WHEN kind NOT IN ('upsert','delete','delete_ids') THEN 1 ELSE 0 END),0),"
        "min(id)<=(SELECT CAST(value AS INTEGER) FROM metadata WHERE key=?) "
        "FROM queue WHERE project=? AND db=?");
    s.bind(1, "flush." + db).bind(2, project).bind(3, db);
    s.step();
    return {s.number(0), s.number(1), s.number(2), s.number(3), s.number(4),
            s.number(5) != 0, s.number(6) != 0};
}
std::int64_t Store::enqueue(const std::string &project, const std::string &db, int generation,
                            const std::string &kind, const json &payload, const json &schema) {
    const auto own = transaction_ ? queue_usage() : observe_queue_usage();
    auto queued = own.first, bytes = own.second;
    // Enqueues are serialized by the coordinator. Splitting metadata across
    // projects must not multiply the service-wide persistent queue budget.
    if (directory_.parent_path().filename() == "projects") {
        const auto root = directory_.parent_path().parent_path();
        std::set<fs::path> live{directory_};
        for (const auto &name : list_projects(root)) {
            const auto path = project_directory(root, name);
            live.insert(path);
            if (path == directory_)
                continue;
            Usage usage;
            try {
                usage = budget_snapshots().read(path);
            } catch (const std::exception &) {
                usage = budget_snapshots().known(path);
            }
            queued = std::min(queue_count_limit, queued + usage.first);
            bytes = std::min(queue_byte_limit, bytes + usage.second);
        }
        budget_snapshots().prune(directory_.parent_path(), live);
    }
    if (queued >= queue_count_limit)
        throw Error(503, "write_queue_full", "Persistent write queue is full");
    const auto data = payload.dump(), definition = schema.dump();
    const auto added_bytes = static_cast<std::int64_t>(data.size() + definition.size());
    if (bytes + added_bytes > queue_byte_limit)
        throw Error(503, "write_queue_full", "Persistent write queue byte budget exceeded");
    // Reserve before INSERT/COMMIT, retaining the pre-transaction snapshot if
    // earlier operations deleted rows. Rollback or a lost reply cannot release it.
    remember_usage(
        {std::max(own.first + 1, write_transaction_ ? committed_usage_.first : 0),
         std::max(own.second + added_bytes, write_transaction_ ? committed_usage_.second : 0)},
        true);
    auto s = sql(
        "INSERT INTO queue(project,db,generation,kind,payload,schema,documents,created_ms,bytes) "
        "VALUES(?,?,?,?,?,?,?,?,?)");
    s.bind(1, project)
        .bind(2, db)
        .bind(3, generation)
        .bind(4, kind)
        .bind(5, data)
        .bind(6, definition)
        .bind(7, (kind == "upsert" || kind == "delete_ids")
                     ? static_cast<std::int64_t>(payload.size())
                     : (kind == "delete" ? 1 : 0))
        .bind(8, wall_time_ms())
        .bind(9, static_cast<std::int64_t>(data.size() + definition.size()))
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
fs::path reader_lock_path(const fs::path &root, const std::string &project, const std::string &db,
                          int generation) {
    return project_directory(root, project) /
           ("reader." + db + ".g" + std::to_string(generation) + ".lock");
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
