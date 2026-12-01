#pragma once
#include "core.hpp"
#include <sqlite3.h>
#include <optional>
namespace xs {
fs::path project_directory(const fs::path &root, const std::string &project);
std::vector<std::string> list_projects(const fs::path &root);
void prune_queue_snapshots(const fs::path &root);
class ProjectDirectory {
    friend class ProjectGate;
    fs::path path_;
    int fd_ = -1, metadata_fd_ = -1;

  public:
    explicit ProjectDirectory(fs::path path);
    ~ProjectDirectory();
    ProjectDirectory(const ProjectDirectory &) = delete;
    ProjectDirectory &operator=(const ProjectDirectory &) = delete;
    bool current() const;
    void enter() const;
    void touch(const std::string &name) const;
    int open_publication() const;
    std::optional<std::string> read_file(const std::string &name, std::size_t limit) const;
    void write_file(const std::string &name, const std::string &data) const;
    void remove_file(const std::string &name) const;
};
class Statement {
    sqlite3_stmt *stmt_ = nullptr;

  public:
    Statement(sqlite3 *db, const char *sql);
    ~Statement();
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;
    Statement &bind(int i, const std::string &value);
    Statement &bind(int i, std::int64_t value);
    bool step();
    std::string text(int i) const;
    std::int64_t number(int i) const;
};
class Store {
    sqlite3 *db_ = nullptr;
    bool transaction_ = false, write_transaction_ = false;
    fs::path directory_;
    std::string directory_token_;
    std::pair<std::int64_t, std::int64_t> committed_usage_{};
    std::pair<std::int64_t, std::int64_t> queue_usage();
    void remember_usage(std::pair<std::int64_t, std::int64_t> usage, bool reserve = false);

  public:
    explicit Store(const fs::path &root, bool initialize = false, bool readonly = false);
    ~Store();
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;
    Statement sql(const char *sql) { return Statement(db_, sql); }
    void exec(const char *sql);
    void begin(bool write = true);
    void commit();
    // Coordinator startup/admission only: remember a committed queue snapshot.
    std::pair<std::int64_t, std::int64_t> observe_queue_usage();
    std::string identity();
    std::string new_id();
    json project(const std::string &project);
    json database(const std::string &project, const std::string &db);
    json databases(const std::string &project);
    json primary(const std::string &project);
    json search_indexes(const std::string &project);
    json project_status(const std::string &project, const Config &config);
    PendingImport pending(const std::string &project, const std::string &db);
    std::int64_t enqueue(const std::string &project, const std::string &db, int generation,
                         const std::string &kind, const json &payload, const json &schema);
};
} // namespace xs
