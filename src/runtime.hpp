#pragma once
#include "storage.hpp"
#include "worker_pool.hpp"
#include <atomic>
#include <memory>
namespace xs {
// Anonymous shared memory exists only for this master's process family. Project
// barriers themselves live in project metadata and remain independent units.
class Runtime {
  public:
    static constexpr unsigned worker_watch_count = 64, query_watch_count = 64,
                              importer_watch_count = 32;
    enum Counter {
        http_received,
        http_2xx,
        http_3xx,
        http_4xx,
        http_5xx,
        http_other,
        http_timeouts,
        http_disconnected,
        discarded_results,
        worker_restarts,
        coordinator_restarts,
        worker_retirements,
        forced_worker_kills,
        restart_failures,
        importer_started,
        importer_completed,
        importer_failed,
        importer_obsolete,
        importer_spawn_failed,
        counter_count
    };
    enum Stage {
        http_ipc,
        coordinator_http,
        metadata_open,
        transaction_begin,
        transaction_commit,
        metadata_close,
        stage_count
    };
    struct ImporterSample {
        std::uint64_t pid = 0, started_ms = 0, kind = 0;
        std::string identity;
    };

  private:
    struct AtomicTiming {
        std::atomic<std::uint64_t> count{0}, total_us{0}, max_us{0};
        std::atomic<std::uint64_t> buckets[Pool::timing_limits_us.size()]{};
        void record(std::uint64_t us);
        void assign(const Pool::Timing &value);
        Pool::Timing read() const;
    };
    struct AtomicPool {
        std::atomic<std::uint64_t> queued{0}, running{0}, bytes{0}, accepted{0}, completed{0},
            rejected{0}, threads{0}, capacity{0};
        AtomicTiming wait, execution;
        void assign(const Pool::Snapshot &value);
        Pool::Snapshot read() const;
    };
    struct WorkerSample {
        std::atomic<std::uint64_t> pid{0}, slot{0}, sampled_ms{0}, pending{0}, responses{0},
            dictionary_templates{0}, connections{0}, cpu_user_us{0}, cpu_system_us{0}, peak_rss{0};
        AtomicPool query, control;
    };
    struct ImporterWatch {
        std::atomic<std::uint64_t> pid{0}, started_ms{0}, kind{0}, tag0{0}, tag1{0};
    };
    struct WorkerWatch {
        std::atomic<std::uint64_t> retirement{0}; // 1=requested, 2=master authorised
        std::atomic<std::uint64_t> deadlines[query_watch_count]{};
        WorkerSample sample;
    };
    struct Clock {
        std::atomic<std::uint64_t> changed{1}, committed{1};
        WorkerWatch workers[worker_watch_count];
        std::atomic<std::uint64_t> counters[counter_count]{};
        std::uint64_t master_pid = 0, started_ms = 0, started_wall_ms = 0;
        WorkerSample coordinator;
        AtomicTiming write_stages[stage_count];
        std::atomic<std::uint64_t> importer_version{0}, importer_sampled_ms{0};
        ImporterWatch importers[importer_watch_count];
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
    void count(Counter counter, std::uint64_t value = 1) {
        clock_->counters[counter].fetch_add(value, std::memory_order_relaxed);
    }
    void response(int status);
    void measure(Stage stage, std::uint64_t elapsed_us);
    void sample_worker(unsigned worker, unsigned slot, std::uint64_t pending,
                       std::uint64_t responses, std::uint64_t connections,
                       const Pool::Snapshot &query, const Pool::Snapshot &control,
                       std::uint64_t dictionary_templates = 0);
    void sample_coordinator(std::uint64_t connections, const Pool::Snapshot &writer);
    void clear_worker(unsigned worker);
    void sample_importers(const std::vector<ImporterSample> &samples);
    json importer_activity(const std::string &identity = "") const;
    json diagnostics(const Config &config) const;
};
// Metadata measurements are enabled only inside a forwarded HTTP mutation.
// Other coordinator reports and query readers do not mix into these stages.
class StorageMeasurements {
    Runtime *previous_;

  public:
    explicit StorageMeasurements(Runtime *runtime);
    ~StorageMeasurements();
    StorageMeasurements(const StorageMeasurements &) = delete;
    StorageMeasurements &operator=(const StorageMeasurements &) = delete;
};
class StageTimer {
    Runtime *runtime_;
    Runtime::Stage stage_;
    std::uint64_t began_;

  public:
    explicit StageTimer(Runtime::Stage stage, Runtime *runtime = nullptr);
    ~StageTimer();
    StageTimer(const StageTimer &) = delete;
    StageTimer &operator=(const StageTimer &) = delete;
};
std::uint64_t monotonic_ms();
std::uint64_t monotonic_us();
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
