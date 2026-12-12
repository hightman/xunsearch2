#pragma once
#include <nlohmann/json.hpp>
#include "import_policy.hpp"
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>
#include <cstdint>
#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
namespace xs {
using json = nlohmann::json;
namespace fs = std::filesystem;
struct Error : std::runtime_error {
    int status;
    std::string code;
    Error(int s, std::string c, std::string m)
        : runtime_error(std::move(m)), status(s), code(std::move(c)) {}
};
inline void require(bool condition, const std::string &message) {
    if (!condition)
        throw Error(400, "invalid_request", message);
}
inline void object(const json &j) {
    require(j.is_object(), "Expected a JSON object");
}
inline std::string str(const json &j, const std::string &key) {
    require(j.contains(key) && j.at(key).is_string(), "Expected string: " + key);
    return j.at(key).get<std::string>();
}
inline void keys(const json &j, std::initializer_list<const char *> allowed) {
    object(j);
    for (auto it = j.begin(); it != j.end(); ++it) {
        bool found = false;
        for (const auto *name : allowed)
            if (it.key() == name)
                found = true;
        require(found, "Unknown property: " + it.key());
    }
}
void valid_name(const std::string &s);
std::string prefix(unsigned slot);
json make_fields(const json &fields, unsigned first_vno = 0, bool project = true);
json encode_document(const std::string &id, const json &values, const json &schema);
json encode_fields(const json &values, const json &schema);
fs::path reader_lock_path(const fs::path &root, const std::string &project, const std::string &db,
                          int generation);
struct ReplyScope;
class Runtime;
struct QueryBudget;
struct Reply {
    int status = 200;
    std::string body;
    std::string content_type = "application/json; charset=utf-8";
    std::shared_ptr<ReplyScope> scope = nullptr;
    json search_log = nullptr;
    static Reply data(int status, const json &j) {
        return {status, j.dump(), "application/json; charset=utf-8"};
    }
};
struct Request {
    std::string method, path, body;
    std::string instance;
    std::int64_t revision = 0;
    std::uint64_t ingress_epoch = 0;
    std::string ingress_session;
    std::string authorization;
    std::shared_ptr<QueryBudget> query_budget = nullptr;
};
// A query pins only the generations it actually reads, not every database in the service.
class IndexLease {
    std::vector<int> locks_;

  public:
    explicit IndexLease(std::vector<fs::path> paths);
    ~IndexLease();
    IndexLease(const IndexLease &) = delete;
    IndexLease &operator=(const IndexLease &) = delete;
};
class ProjectDirectory;
class ProjectGate {
    int fd_ = -1;

  public:
    ProjectGate(const ProjectDirectory &directory, bool exclusive, bool blocking = true);
    ~ProjectGate();
    void unlock();
    bool locked() const { return fd_ >= 0; }
    ProjectGate(const ProjectGate &) = delete;
    ProjectGate &operator=(const ProjectGate &) = delete;
};
bool index_in_use(const fs::path &path);
struct Config {
    std::shared_ptr<Runtime> runtime;
    fs::path root = "./data";
    std::string host = "127.0.0.1";
    int port = 8380, workers = 2, query_threads = 4, control_threads = 2, capacity = 256,
        importers = 4;
    ImportPolicy import_policy;
    int log_retention_days = 30, log_flush_seconds = 60;
    int candidate_update_seconds = 1800, candidate_full_seconds = 86400;
    int query_timeout_ms = 60000, query_cancel_grace_ms = 5000, worker_drain_ms = 60000;
    int worker_watch = -1, worker_slot = 0;
    std::string log_timezone = "local";
    std::int64_t archive_documents = 100000, archive_bytes = 256 * 1024 * 1024;
    bool archive_due(const json &layout) const {
        const auto documents = layout.value("delta_documents", std::int64_t(0));
        return documents > 0 && ((archive_documents > 0 && documents >= archive_documents) ||
                                 (archive_bytes > 0 &&
                                  layout.value("delta_bytes", std::int64_t(0)) >= archive_bytes));
    }
    bool coordinator = false;
    int supervisor_pid = 0;
    std::string executable;
    std::string auth_user, auth_password;
    std::function<void(const std::string &)> pause_importers, resume_importers;
    std::function<void()> wake_importers;
};
Reply execute(const Config &config, const Request &request);
bool is_query_request(const Request &request);
Reply failure(const std::exception &e);
int run_http(const Config &config, int listener, int ready_fd);
int run_master(const Config &config, int root_lock);
int run_coordinator(const Config &config, int listener, int ready_fd);
int run_importer(const fs::path &root, const std::string &project, const std::string &db,
                 std::int64_t epoch, const std::string &identity, int owner,
                 const std::string &writer_nonce, bool archive, int log_retention_days,
                 bool candidates_allowed);
int prepare_reset(const fs::path &root, const std::string &project, const std::string &identity,
                  int generation, std::int64_t sequence, int owner, const std::string &delta_id);
int publish_index(const fs::path &root, const std::string &project, const std::string &name,
                  const std::string &identity, std::int64_t epoch, const std::string &publication,
                  int owner);
json search(const fs::path &root, const std::string &project, const json &schema,
            const json &databases, const json &query, std::string *log_text = nullptr);
json search_auxiliary(const fs::path &root, const std::string &project, const json &schema,
                      const json &business_states, const json &log_states, const std::string &mode,
                      const json &body);
Reply read_synonyms(const fs::path &root, const std::string &project, const json &states,
                    const json &options, bool export_text = false);
json read_document(const fs::path &root, const std::string &project, const json &schema,
                   const json &indexes, const std::string &id);
} // namespace xs
