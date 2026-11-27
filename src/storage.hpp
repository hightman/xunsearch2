#pragma once
#include "core.hpp"
#include <sqlite3.h>
namespace xs {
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
    bool transaction_ = false;

  public:
    explicit Store(const fs::path &root, bool initialize = false, bool readonly = false);
    ~Store();
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;
    Statement sql(const char *sql) { return Statement(db_, sql); }
    void exec(const char *sql);
    void begin(bool write = true);
    void commit();
    json project(const std::string &project);
    json database(const std::string &project, const std::string &db);
    json databases(const std::string &project);
    json primary(const std::string &project);
    json search_indexes(const std::string &project);
    json project_status(const std::string &project);
    std::int64_t enqueue(const std::string &project, const std::string &db, int generation,
                         const std::string &kind, const json &payload, const json &schema);
};
} // namespace xs
