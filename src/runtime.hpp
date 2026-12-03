#pragma once
#include "storage.hpp"
#include <atomic>
#include <memory>
namespace xs {
// Anonymous shared memory exists only for this master's process family. Project
// barriers themselves live in project metadata and remain independent units.
class Runtime {
  public:
    static constexpr unsigned worker_watch_count = 64, query_watch_count = 64;

  private:
    struct WorkerWatch {
        std::atomic<std::uint64_t> retirement{0}; // 1=requested, 2=master authorised
        std::atomic<std::uint64_t> deadlines[query_watch_count]{};
    };
    struct Clock {
        std::atomic<std::uint64_t> changed{1}, committed{1};
        WorkerWatch workers[worker_watch_count];
    };
    Clock *clock_;

  public:
    const std::string session;
    Runtime();
    ~Runtime();
    Runtime(const Runtime &) = delete;
    Runtime &operator=(const Runtime &) = delete;
    std::uint64_t changed() const { return clock_->changed.load(); }
    std::uint64_t committed() const { return clock_->committed.load(); }
    std::uint64_t advance() { return clock_->changed.fetch_add(1) + 1; }
    void publish(std::uint64_t ticket) { clock_->committed.store(ticket); }
    void recover() { publish(changed()); }
    void reset_worker(unsigned worker);
    void watch_query(unsigned worker, unsigned thread, std::uint64_t deadline);
    bool worker_overdue(unsigned worker, std::uint64_t now) const;
    std::uint64_t retirement(unsigned worker) const;
    void retire_worker(unsigned worker, std::uint64_t state);
};
std::uint64_t monotonic_ms();
struct QueryBudget {
    std::uint64_t deadline;
    std::atomic<bool> cancelled{false};
    explicit QueryBudget(int timeout_ms);
};
class QueryExecution {
    const Config &config_;
    unsigned thread_;
    QueryBudget *previous_;
    bool watched_ = false;

  public:
    QueryExecution(const Config &config, unsigned thread,
                   const std::shared_ptr<QueryBudget> &budget);
    ~QueryExecution();
    QueryExecution(const QueryExecution &) = delete;
    QueryExecution &operator=(const QueryExecution &) = delete;
};
void query_checkpoint();
struct ReplyScope {
    std::string project, identity;
    std::int64_t revision;
    std::uint64_t observed;
    int fd = -1;
    ~ReplyScope();
};
std::uint64_t change_barrier(const Config &config, Store &store);
void check_admission(const Config &config, const Request &request, Store &store);
std::shared_ptr<ReplyScope> reply_scope(const Config &config, const std::string &project,
                                        const ProjectDirectory &directory, Store &store);
std::shared_ptr<ReplyScope> refresh_scope(const Config &config, const ReplyScope &old);
} // namespace xs
