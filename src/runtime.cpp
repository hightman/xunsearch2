#include "runtime.hpp"
#include <sys/mman.h>
#include <unistd.h>
#include <random>
#include <new>
#include <chrono>
#include <sys/resource.h>
namespace xs {
namespace {
thread_local QueryBudget *current_query = nullptr;
thread_local Runtime *storage_measurements = nullptr;
std::string new_session() {
    std::random_device random;
    const char hex[] = "0123456789abcdef";
    std::string result;
    for (int i = 0; i < 16; ++i) {
        const auto byte = random() & 255;
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}
} // namespace
Runtime::Runtime() : session(new_session()) {
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                  "Shared runtime requires lock-free 64-bit atomics");
    void *memory =
        mmap(nullptr, sizeof(Clock), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (memory == MAP_FAILED)
        throw std::runtime_error("Cannot create shared runtime clock");
    clock_ = new (memory) Clock;
    clock_->master_pid = getpid();
    clock_->started_ms = monotonic_ms();
    clock_->started_wall_ms = wall_time_ms();
}
Runtime::~Runtime() {
    munmap(clock_, sizeof(Clock));
}
std::uint64_t monotonic_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void Runtime::reset_worker(unsigned worker) {
    clear_worker(worker);
    clock_->workers[worker].retirement.store(0);
    for (auto &deadline : clock_->workers[worker].deadlines)
        deadline.store(0);
}
void Runtime::watch_query(unsigned worker, unsigned thread, std::uint64_t deadline) {
    clock_->workers[worker].deadlines[thread].store(deadline);
}
bool Runtime::worker_overdue(unsigned worker, std::uint64_t now) const {
    for (const auto &deadline : clock_->workers[worker].deadlines) {
        const auto value = deadline.load();
        if (value && now >= value)
            return true;
    }
    return false;
}
std::uint64_t Runtime::retirement(unsigned worker) const {
    return clock_->workers[worker].retirement.load();
}
void Runtime::retire_worker(unsigned worker, std::uint64_t state) {
    // A repeated SIGUSR1 must not undo the master's drain authorization.
    auto &retirement = clock_->workers[worker].retirement;
    auto previous = retirement.load();
    while (previous < state && !retirement.compare_exchange_weak(previous, state)) {
    }
}
StorageMeasurements::StorageMeasurements(Runtime *runtime) : previous_(storage_measurements) {
    storage_measurements = runtime;
}
StorageMeasurements::~StorageMeasurements() {
    storage_measurements = previous_;
}
StageTimer::StageTimer(Runtime::Stage stage, Runtime *runtime)
    : runtime_(runtime ? runtime : storage_measurements), stage_(stage),
      began_(runtime_ ? monotonic_us() : 0) {
}
StageTimer::~StageTimer() {
    if (runtime_)
        runtime_->measure(stage_, monotonic_us() - began_);
}
void Runtime::AtomicTiming::record(std::uint64_t us) {
    count.fetch_add(1, std::memory_order_relaxed);
    total_us.fetch_add(us, std::memory_order_relaxed);
    auto maximum = max_us.load(std::memory_order_relaxed);
    while (maximum < us && !max_us.compare_exchange_weak(maximum, us, std::memory_order_relaxed)) {
    }
    const auto index =
        std::lower_bound(Pool::timing_limits_us.begin(), Pool::timing_limits_us.end(), us) -
        Pool::timing_limits_us.begin();
    buckets[index].fetch_add(1, std::memory_order_relaxed);
}
void Runtime::measure(Stage stage, std::uint64_t elapsed_us) {
    clock_->write_stages[stage].record(elapsed_us);
}
void Runtime::AtomicTiming::assign(const Pool::Timing &value) {
    count.store(value.count, std::memory_order_relaxed);
    total_us.store(value.total_us, std::memory_order_relaxed);
    max_us.store(value.max_us, std::memory_order_relaxed);
    for (std::size_t i = 0; i < value.buckets.size(); ++i)
        buckets[i].store(value.buckets[i], std::memory_order_relaxed);
}
Pool::Timing Runtime::AtomicTiming::read() const {
    Pool::Timing value;
    value.count = count.load(std::memory_order_relaxed);
    value.total_us = total_us.load(std::memory_order_relaxed);
    value.max_us = max_us.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < value.buckets.size(); ++i)
        value.buckets[i] = buckets[i].load(std::memory_order_relaxed);
    return value;
}
void Runtime::AtomicPool::assign(const Pool::Snapshot &value) {
    queued.store(value.queued, std::memory_order_relaxed);
    running.store(value.running, std::memory_order_relaxed);
    bytes.store(value.bytes, std::memory_order_relaxed);
    accepted.store(value.accepted, std::memory_order_relaxed);
    completed.store(value.completed, std::memory_order_relaxed);
    rejected.store(value.rejected, std::memory_order_relaxed);
    threads.store(value.threads, std::memory_order_relaxed);
    capacity.store(value.capacity, std::memory_order_relaxed);
    wait.assign(value.wait);
    execution.assign(value.execution);
}
Pool::Snapshot Runtime::AtomicPool::read() const {
    return {queued.load(std::memory_order_relaxed),
            running.load(std::memory_order_relaxed),
            bytes.load(std::memory_order_relaxed),
            accepted.load(std::memory_order_relaxed),
            completed.load(std::memory_order_relaxed),
            rejected.load(std::memory_order_relaxed),
            threads.load(std::memory_order_relaxed),
            capacity.load(std::memory_order_relaxed),
            wait.read(),
            execution.read()};
}
namespace {
json timing_json(const Pool::Timing &value) {
    json buckets = json::array();
    for (std::size_t i = 0; i < value.buckets.size(); ++i)
        buckets.push_back(
            {{"upper_ms", i + 1 == value.buckets.size() ? json(nullptr)
                                                        : json(Pool::timing_limits_us[i] / 1000.0)},
             {"count", value.buckets[i]}});
    return {{"count", value.count},
            {"total_ms", value.total_us / 1000.0},
            {"mean_ms", value.count ? value.total_us / (1000.0 * value.count) : 0.0},
            {"max_ms", value.max_us / 1000.0},
            {"histogram", buckets}};
}
json pool_json(const Pool::Snapshot &value) {
    return {{"queued", value.queued},
            {"running", value.running},
            {"queued_bytes", value.bytes},
            {"threads", value.threads},
            {"capacity", value.capacity},
            {"accepted", value.accepted},
            {"completed", value.completed},
            {"rejected", value.rejected},
            {"wait_ms", timing_json(value.wait)},
            {"execution_ms", timing_json(value.execution)}};
}
template <class Sample> void process_usage(Sample &sample) {
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0)
        return;
    sample.cpu_user_us.store(static_cast<std::uint64_t>(usage.ru_utime.tv_sec) * 1000000 +
                                 usage.ru_utime.tv_usec,
                             std::memory_order_relaxed);
    sample.cpu_system_us.store(static_cast<std::uint64_t>(usage.ru_stime.tv_sec) * 1000000 +
                                   usage.ru_stime.tv_usec,
                               std::memory_order_relaxed);
#ifdef __APPLE__
    sample.peak_rss.store(usage.ru_maxrss, std::memory_order_relaxed);
#else
    sample.peak_rss.store(static_cast<std::uint64_t>(usage.ru_maxrss) * 1024,
                          std::memory_order_relaxed);
#endif
}
std::array<std::uint64_t, 2> identity_tag(const std::string &identity) {
    if (identity.size() != 32)
        throw std::runtime_error("Invalid diagnostic project identity");
    std::array<std::uint64_t, 2> tag{};
    for (unsigned i = 0; i < 32; ++i) {
        const auto c = identity[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            throw std::runtime_error("Invalid diagnostic project identity");
        tag[i / 16] = tag[i / 16] * 16 + (c <= '9' ? c - '0' : c - 'a' + 10);
    }
    return tag;
}
} // namespace
void Runtime::response(int status) {
    const auto group = status / 100;
    count(group >= 2 && group <= 5 ? static_cast<Counter>(http_2xx + group - 2) : http_other);
    if (status == 504)
        count(http_timeouts);
}
void Runtime::sample_worker(unsigned worker, unsigned slot, std::uint64_t pending,
                            std::uint64_t responses, std::uint64_t connections,
                            const Pool::Snapshot &query, const Pool::Snapshot &control,
                            std::uint64_t dictionary_templates) {
    auto &sample = clock_->workers[worker].sample;
    sample.slot.store(slot + 1, std::memory_order_relaxed);
    sample.pending.store(pending, std::memory_order_relaxed);
    sample.dictionary_templates.store(dictionary_templates, std::memory_order_relaxed);
    sample.responses.store(responses, std::memory_order_relaxed);
    sample.connections.store(connections, std::memory_order_relaxed);
    sample.query.assign(query);
    sample.control.assign(control);
    process_usage(sample);
    sample.sampled_ms.store(monotonic_ms(), std::memory_order_relaxed);
    sample.pid.store(getpid(), std::memory_order_release);
}
void Runtime::sample_coordinator(std::uint64_t connections, const Pool::Snapshot &writer) {
    auto &sample = clock_->coordinator;
    sample.connections.store(connections, std::memory_order_relaxed);
    sample.control.assign(writer);
    process_usage(sample);
    sample.sampled_ms.store(monotonic_ms(), std::memory_order_relaxed);
    sample.pid.store(getpid(), std::memory_order_release);
}
void Runtime::clear_worker(unsigned worker) {
    clock_->workers[worker].sample.pid.store(0, std::memory_order_release);
}
void Runtime::sample_importers(const std::vector<ImporterSample> &samples) {
    std::array<std::array<std::uint64_t, 2>, importer_watch_count> tags{};
    for (unsigned i = 0; i < std::min<std::size_t>(samples.size(), importer_watch_count); ++i)
        tags[i] = identity_tag(samples[i].identity);
    // These infrequent fixed-size samples use a single SC order, including the
    // payload. A project reader must never match an old identity to a new PID.
    auto version = clock_->importer_version.load(std::memory_order_seq_cst);
    const auto begin = (version & 1) ? version + 2 : version + 1;
    clock_->importer_version.store(begin, std::memory_order_seq_cst);
    for (unsigned i = 0; i < importer_watch_count; ++i) {
        auto &target = clock_->importers[i];
        const bool present = i < samples.size();
        const auto &tag = tags[i];
        target.pid.store(present ? samples[i].pid : 0, std::memory_order_seq_cst);
        target.started_ms.store(present ? samples[i].started_ms : 0, std::memory_order_seq_cst);
        target.kind.store(present ? samples[i].kind : 0, std::memory_order_seq_cst);
        target.tag0.store(tag[0], std::memory_order_seq_cst);
        target.tag1.store(tag[1], std::memory_order_seq_cst);
    }
    clock_->importer_sampled_ms.store(monotonic_ms(), std::memory_order_seq_cst);
    clock_->importer_version.store(begin + 1, std::memory_order_seq_cst);
}
json Runtime::importer_activity(const std::string &identity) const {
    const auto wanted = identity.empty() ? std::array<std::uint64_t, 2>{} : identity_tag(identity);
    const auto now = monotonic_ms();
    const auto version = clock_->importer_version.load(std::memory_order_seq_cst);
    json items = json::array();
    const char *kinds[] = {"index", "log", "archive", "candidate_full", "candidate_incremental"};
    if (!(version & 1)) {
        for (const auto &item : clock_->importers) {
            auto pid = item.pid.load(std::memory_order_seq_cst);
            if (!pid ||
                (!identity.empty() && (item.tag0.load(std::memory_order_seq_cst) != wanted[0] ||
                                       item.tag1.load(std::memory_order_seq_cst) != wanted[1])))
                continue;
            const auto began = item.started_ms.load(std::memory_order_seq_cst);
            const auto kind = item.kind.load(std::memory_order_seq_cst);
            items.push_back({{"pid", pid},
                             {"kind", kinds[std::min<std::uint64_t>(kind, 4)]},
                             {"elapsed_ms", now >= began ? now - began : 0}});
        }
    }
    const auto sampled = clock_->importer_sampled_ms.load(std::memory_order_seq_cst);
    const bool valid = !(version & 1) && sampled &&
                       clock_->importer_version.load(std::memory_order_seq_cst) == version;
    return {{"available", valid},
            {"sample_age_ms", sampled ? json(now >= sampled ? now - sampled : 0) : json(nullptr)},
            {"items", valid ? items : json::array()}};
}
json Runtime::diagnostics(const Config &config) const {
    const auto now = monotonic_ms();
    auto process = [&](const WorkerSample &sample) {
        const auto sampled = sample.sampled_ms.load(std::memory_order_relaxed);
        return json{
            {"pid", sample.pid.load(std::memory_order_acquire)},
            {"sample_age_ms", now >= sampled ? now - sampled : 0},
            {"connections", sample.connections.load(std::memory_order_relaxed)},
            {"cpu_user_ms", sample.cpu_user_us.load(std::memory_order_relaxed) / 1000.0},
            {"cpu_system_ms", sample.cpu_system_us.load(std::memory_order_relaxed) / 1000.0},
            {"peak_rss_bytes", sample.peak_rss.load(std::memory_order_relaxed)}};
    };
    json workers = json::array();
    for (const auto &worker : clock_->workers) {
        const auto pid = worker.sample.pid.load(std::memory_order_acquire);
        if (!pid)
            continue;
        auto entry = process(worker.sample);
        const auto state = worker.retirement.load();
        entry["state"] = state == 2 ? "draining" : state == 1 ? "retiring" : "active";
        entry["slot"] = worker.sample.slot.load(std::memory_order_relaxed);
        entry["in_flight"] = worker.sample.pending.load(std::memory_order_relaxed);
        entry["response_bytes"] = worker.sample.responses.load(std::memory_order_relaxed);
        entry["dictionary_templates"] =
            worker.sample.dictionary_templates.load(std::memory_order_relaxed);
        entry["query_pool"] = pool_json(worker.sample.query.read());
        entry["control_pool"] = pool_json(worker.sample.control.read());
        if (worker.sample.pid.load(std::memory_order_acquire) == pid)
            workers.push_back(std::move(entry));
    }
    json coordinator = nullptr;
    if (clock_->coordinator.pid.load(std::memory_order_acquire)) {
        coordinator = process(clock_->coordinator);
        coordinator["writer_pool"] = pool_json(clock_->coordinator.control.read());
    }
    auto value = [&](Counter key) { return clock_->counters[key].load(std::memory_order_relaxed); };
    return {
        {"session", session},
        {"master_pid", clock_->master_pid},
        {"started_at_ms", clock_->started_wall_ms},
        {"uptime_ms", now - clock_->started_ms},
        {"http",
         {{"received", value(http_received)},
          {"responses_2xx", value(http_2xx)},
          {"responses_3xx", value(http_3xx)},
          {"responses_4xx", value(http_4xx)},
          {"responses_5xx", value(http_5xx)},
          {"responses_other", value(http_other)},
          {"timeouts", value(http_timeouts)},
          {"client_disconnects", value(http_disconnected)},
          {"discarded_results", value(discarded_results)}}},
        {"process_events",
         {{"worker_restarts", value(worker_restarts)},
          {"coordinator_restarts", value(coordinator_restarts)},
          {"worker_retirements", value(worker_retirements)},
          {"forced_worker_kills", value(forced_worker_kills)},
          {"restart_failures", value(restart_failures)}}},
        {"write_stages_ms",
         {{"http_ipc", timing_json(clock_->write_stages[http_ipc].read())},
          {"coordinator_http", timing_json(clock_->write_stages[coordinator_http].read())},
          {"metadata_open", timing_json(clock_->write_stages[metadata_open].read())},
          {"metadata_close", timing_json(clock_->write_stages[metadata_close].read())},
          {"transaction_begin", timing_json(clock_->write_stages[transaction_begin].read())},
          {"transaction_commit", timing_json(clock_->write_stages[transaction_commit].read())}}},
        {"workers", workers},
        {"coordinator", coordinator},
        {"importers",
         {{"started", value(importer_started)},
          {"completed", value(importer_completed)},
          {"failed", value(importer_failed)},
          {"obsolete", value(importer_obsolete)},
          {"spawn_failed", value(importer_spawn_failed)},
          {"activity", importer_activity()}}},
        {"limits",
         {{"workers", config.workers},
          {"query_threads_per_worker", config.query_threads},
          {"control_threads_per_worker", config.control_threads},
          {"queue_capacity_per_pool", config.capacity},
          {"queue_bytes_per_pool", 16 * 1024 * 1024},
          {"response_bytes_per_worker", 32 * 1024 * 1024},
          {"importers", config.importers}}}};
}
std::uint64_t monotonic_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
QueryBudget::QueryBudget(int timeout_ms)
    : deadline(monotonic_ms() + static_cast<std::uint64_t>(timeout_ms)) {
}
QueryExecution::QueryExecution(const Config &config, unsigned thread,
                               const std::shared_ptr<QueryBudget> &budget)
    : config_(config), thread_(thread), previous_(current_query) {
    current_query = budget.get();
    // Do not throw from this constructor: its destructor must clear the shared
    // watch even if the first checkpoint rejects an already expired queued task.
    if (budget && !budget->cancelled.load() && monotonic_ms() < budget->deadline &&
        config.runtime && config.worker_watch >= 0) {
        config.runtime->watch_query(config.worker_watch, thread,
                                    budget->deadline + config.query_cancel_grace_ms);
        watched_ = true;
    }
}
QueryExecution::~QueryExecution() {
    if (watched_)
        config_.runtime->watch_query(config_.worker_watch, thread_, 0);
    current_query = previous_;
}
void query_checkpoint() {
    if (current_query &&
        (current_query->cancelled.load() || monotonic_ms() >= current_query->deadline)) {
        current_query->cancelled.store(true);
        throw Error(504, "query_timeout", "Query deadline exceeded");
    }
}
ReplyScope::~ReplyScope() {
    close(fd);
}
std::uint64_t change_barrier(const Config &config, Store &store) {
    const auto ticket = config.runtime->advance();
    auto update = store.sql("INSERT OR REPLACE INTO metadata(key,value) VALUES('http.barrier',?)");
    update.bind(1, json({{"session", config.runtime->session}, {"epoch", ticket}}).dump()).step();
    return ticket;
}
void check_admission(const Config &config, const Request &request, Store &store) {
    auto barrier = store.sql("SELECT value FROM metadata WHERE key='http.barrier'");
    if (!barrier.step())
        throw Error(503, "project_index_unavailable", "Project barrier is unavailable");
    auto value = json::parse(barrier.text(0));
    if (request.ingress_session != config.runtime->session ||
        (value["session"] == config.runtime->session &&
         request.ingress_epoch < value["epoch"].get<std::uint64_t>()))
        throw Error(409, "project_changed",
                    "Project changed after this request began; retry with current fields");
}
std::shared_ptr<ReplyScope> reply_scope(const Config &config, const std::string &project,
                                        const ProjectDirectory &directory, Store &store) {
    auto scope = std::make_shared<ReplyScope>();
    scope->fd = -1;
    scope->project = project;
    scope->observed = config.runtime->changed();
    scope->identity = store.identity();
    scope->revision = store.project(project)["revision"].get<std::int64_t>();
    scope->fd = directory.open_publication();
    return scope;
}
std::shared_ptr<ReplyScope> refresh_scope(const Config &config, const ReplyScope &old) {
    try {
        const auto path = project_directory(config.root, old.project);
        ProjectDirectory directory(path);
        ProjectGate gate(directory, false);
        Store store(path, false, true);
        auto scope = reply_scope(config, old.project, directory, store);
        if (scope->identity == old.identity && scope->revision == old.revision)
            return scope;
    } catch (const Error &e) {
        if (e.status != 404)
            throw;
    }
    throw Error(409, "project_changed",
                "Project changed before this result was sent; retry the request");
}
} // namespace xs
