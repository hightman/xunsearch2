#include "storage.hpp"
#include "runtime.hpp"
#include "diagnostics.hpp"
#include "index_storage.hpp"
#include "search_log.hpp"
#include "candidates.hpp"
#include "ipc.hpp"
#include "worker_pool.hpp"
#include <event2/event.h>
#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/listener.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/file.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <spawn.h>
#include <signal.h>
#include <map>
#include <set>
#include <atomic>
#include <iostream>
#include <cstring>
#include <future>
extern char **environ;
namespace xs {
namespace {
class Imports {
    Config config_;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false, rescan_ = false;
    std::atomic<bool> finished_{false};
    Pool cleaner_{1, 1};
    std::atomic<bool> cleaning_{false};
    std::set<std::string> paused_;
    struct Pause {
        std::string project;
        std::shared_ptr<std::promise<void>> done;
    };
    std::vector<Pause> pauses_;
    std::function<bool(json)> report_;
    std::deque<json> failures_;
    struct Child {
        std::string project, db, identity, writer_nonce, previous_writer;
        std::int64_t epoch;
        bool obsolete = false, archiver = false, candidate_full = false;
        std::uint64_t started_ms = 0, kind = 0, obsolete_since_ms = 0;
        bool obsolete_kill_sent = false;
    };
    std::map<pid_t, Child> children_;
    std::map<std::pair<std::string, std::string>,
             std::pair<std::int64_t, std::chrono::steady_clock::time_point>>
        backoff_;
    void flush_failures() {
        while (!failures_.empty() && report_(failures_.front()))
            failures_.pop_front();
    }
    void mark_failed(const Child &child, const std::string &message,
                     const std::string &kind = "process_exit") {
        failures_.push_back({{"type", "failed"},
                             {"project", child.project},
                             {"database", child.db},
                             {"sequence", 0},
                             {"epoch", child.epoch},
                             {"identity", child.identity},
                             {"writer_nonce", child.writer_nonce},
                             {"previous_writer", child.previous_writer},
                             {"error", message},
                             {"failure_type", kind}});
        flush_failures();
    }
    bool paused(const std::string &project) {
        std::lock_guard<std::mutex> lock(mutex_);
        return paused_.count(project);
    }
    bool stop_child(pid_t pid) {
        kill(pid, SIGTERM);
        const auto start = std::chrono::steady_clock::now();
        bool forced = false;
        for (;;) {
            int status;
            const auto result = waitpid(pid, &status, WNOHANG);
            if (result == pid || (result < 0 && errno == ECHILD))
                return true;
            if (result < 0 && errno != EINTR)
                return false;
            const auto elapsed = std::chrono::steady_clock::now() - start;
            if (!forced && elapsed >= std::chrono::milliseconds(250)) {
                kill(pid, SIGKILL);
                forced = true;
            }
            if (elapsed >= std::chrono::seconds(2))
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    void process_pauses() {
        std::vector<Pause> requests;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            requests.swap(pauses_);
        }
        for (auto &request : requests) {
            bool stopped = true;
            for (auto it = children_.begin(); it != children_.end();) {
                if (it->second.project != request.project) {
                    ++it;
                    continue;
                }
                if (!stop_child(it->first)) {
                    stopped = false;
                    ++it;
                    continue;
                }
                backoff_.erase({it->second.project, it->second.db});
                if (config_.runtime)
                    config_.runtime->count(Runtime::importer_obsolete);
                it = children_.erase(it);
            }
            if (!stopped) {
                request.done->set_exception(std::make_exception_ptr(
                    Error(503, "importer_stopping",
                          "An importer has not stopped; retry after inspecting logs")));
                continue;
            }
            request.done->set_value();
        }
    }
    void reap() {
        for (auto it = children_.begin(); it != children_.end();) {
            if (!it->second.obsolete) {
                bool current = false;
                try {
                    Store store(project_directory(config_.root, it->second.project), false, true);
                    current = store.identity() == it->second.identity &&
                              store.database(it->second.project, it->second.db)["retry_epoch"] ==
                                  it->second.epoch;
                } catch (const std::exception &) {
                }
                if (!current) {
                    it->second.obsolete = true;
                    it->second.obsolete_since_ms = monotonic_ms();
                    kill(it->first, SIGTERM);
                }
            }
            // SIGTERM remains pending for a SIGSTOP'ed process on Linux.
            // Reclaim obsolete actors asynchronously so a replaced project is
            // not blocked forever, without serial stop_child waits per actor.
            if (it->second.obsolete && !it->second.obsolete_kill_sent &&
                monotonic_ms() - it->second.obsolete_since_ms >= 250) {
                kill(it->first, SIGKILL);
                it->second.obsolete_kill_sent = true;
            }
            int status = 0;
            pid_t pid = waitpid(it->first, &status, WNOHANG);
            if (pid == 0) {
                ++it;
                continue;
            }
            if (pid < 0 && errno == EINTR) {
                ++it;
                continue;
            }
            if (pid > 0 && config_.runtime)
                config_.runtime->count(it->second.obsolete ? Runtime::importer_obsolete
                                       : (WIFEXITED(status) && WEXITSTATUS(status) == 0)
                                           ? Runtime::importer_completed
                                           : Runtime::importer_failed);
            if (pid > 0 && !it->second.obsolete &&
                (!WIFEXITED(status) || WEXITSTATUS(status) != 0)) {
                auto child = it->second;
                backoff_[{child.project, child.db}] = {
                    child.epoch, std::chrono::steady_clock::now() + std::chrono::seconds(5)};
                try {
                    mark_failed(
                        child,
                        WIFSIGNALED(status)
                            ? "Importer terminated by signal " + std::to_string(WTERMSIG(status))
                            : "Importer exited with status " + std::to_string(WEXITSTATUS(status)));
                } catch (const std::exception &e) {
                    std::cerr << "cannot persist importer failure: " << e.what() << '\n';
                }
            } else
                backoff_.erase({it->second.project, it->second.db});
            it = children_.erase(it);
        }
    }
    void cleanup() {
        std::vector<fs::path> trash;
        for (const auto &project : list_projects(config_.root)) {
            try {
                const auto path = project_directory(config_.root, project);
                ProjectDirectory directory(path);
                ProjectGate gate(directory, true);
                Store store(path, false, true);
                std::vector<json> reports;
                std::set<std::string> referenced;
                bool busy = false;
                struct WriterLocks {
                    std::vector<int> fds;
                    ~WriterLocks() {
                        for (int fd : fds)
                            close(fd);
                    }
                } writers;
                for (const auto &state : store.databases(project)) {
                    const auto &layout = state["layout"];
                    // All UUIDs in a manifest (including prepared publications) are protected.
                    std::function<void(const json &)> collect = [&](const json &value) {
                        if (value.is_string())
                            referenced.insert(value.get<std::string>());
                        else if (value.is_structured())
                            for (const auto &item : value)
                                collect(item);
                    };
                    collect(layout);
                    int writer = open((path / (str(state, "name") + ".import.lock")).c_str(),
                                      O_RDWR | O_CLOEXEC | O_NOFOLLOW);
                    if (writer >= 0) {
                        if (flock(writer, LOCK_EX | LOCK_NB) < 0) {
                            close(writer);
                            busy = true;
                        } else
                            writers.fds.push_back(writer);
                    } else if (errno != ENOENT)
                        busy = true;
                    if (layout.contains("publication"))
                        continue;
                    json removed = json::array();
                    for (const auto &entry : layout.value("retired", json::array())) {
                        if (!index_in_use(reader_lock_path(config_.root, project,
                                                           str(state, "name"),
                                                           entry["generation"].get<int>()))) {
                            trash.push_back(path / retired_path(str(entry, "id")));
                            removed.push_back(entry["id"]);
                        }
                    }
                    if (!removed.empty())
                        reports.push_back({{"type", "gc"},
                                           {"project", project},
                                           {"database", state["name"]},
                                           {"identity", store.identity()},
                                           {"removed", removed}});
                }
                if (!busy)
                    for (const auto &item : fs::directory_iterator(path)) {
                        auto name = item.path().filename().string();
                        if (name.rfind(".prepared-", 0) == 0 && name.size() == 42 &&
                            !referenced.count(name.substr(10)) && item.is_directory() &&
                            !item.is_symlink())
                            trash.push_back(item.path());
                        const bool dictionary =
                            name.rfind(".dict-", 0) == 0 && name.size() >= 38 &&
                            std::all_of(name.begin() + 6, name.begin() + 38, [](char c) {
                                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                            });
                        if (((dictionary && name.substr(38) == ".txt" &&
                              !referenced.count(name.substr(6, 32))) ||
                             (dictionary && name.substr(38) == ".txt.tmp") ||
                             name == "dict.txt.tmp") &&
                            item.is_regular_file() && !item.is_symlink())
                            trash.push_back(item.path());
                    }
                // Delete while holding the original project's gate: a same-name replacement
                // must never become the target of cleanup collected from old metadata.
                for (const auto &item : trash) {
                    if (!directory.current())
                        break;
                    fs::remove_all(item);
                }
                if (!trash.empty() && directory.current())
                    sync_index_directory(path);
                trash.clear();
                if (directory.current())
                    for (const auto &report : reports)
                        report_(report);
            } catch (const std::exception &e) {
                trash.clear();
                std::cerr << "project cleanup " << project << ": " << e.what() << '\n';
            }
        }
        for (const auto &entry : fs::directory_iterator(config_.root / "projects")) {
            const auto name = entry.path().filename().string();
            if (name.rfind(".deleted-", 0) != 0 || name.size() != 41 ||
                !std::all_of(
                    name.begin() + 9, name.end(),
                    [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }) ||
                !entry.is_directory() || entry.is_symlink())
                continue;
            ProjectDirectory deleted_directory(entry.path());
            ProjectGate deleted_gate(deleted_directory, true, false);
            if (!deleted_gate.locked())
                continue;
            std::vector<int> locks;
            bool busy = false;
            for (const auto &item : fs::recursive_directory_iterator(entry.path())) {
                const auto filename = item.path().filename().string();
                if (filename.find(".import.lock") == std::string::npos &&
                    filename.rfind("reader.", 0) != 0)
                    continue;
                if (!item.is_regular_file() || item.is_symlink())
                    continue;
                int fd = open(item.path().c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
                if (fd < 0) {
                    busy = true;
                    break;
                }
                if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
                    close(fd);
                    busy = true;
                    break;
                }
                locks.push_back(fd);
            }
            if (!busy)
                trash.push_back(entry.path());
            for (int fd : locks)
                close(fd);
        }
        for (const auto &path : trash)
            fs::remove_all(path);
    }
    void run() {
        std::string last_project;
        auto next_cleanup = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (true) {
            process_pauses();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                // A pause can arrive between process_pauses() and request_stop().
                // Its writer waits on a promise that only this thread can fulfill.
                if (stopping_ && pauses_.empty())
                    break;
                if (stopping_)
                    continue;
                rescan_ = false;
            }
            try {
                flush_failures();
                reap();
                if (children_.size() < static_cast<std::size_t>(config_.importers)) {
                    auto projects = list_projects(config_.root);
                    // Resume after the last project examined, even if one pass
                    // consumed several slots. A hot prefix must not monopolize them.
                    std::rotate(projects.begin(),
                                std::upper_bound(projects.begin(), projects.end(), last_project),
                                projects.end());
                    for (const auto &project : projects) {
                        if (children_.size() >= static_cast<std::size_t>(config_.importers))
                            break;
                        last_project = project;
                        if (paused(project))
                            continue;
                        try {
                            Store store(project_directory(config_.root, project), false, true);
                            auto identity = store.identity();
                            const auto candidates = candidate_state(store);
                            if (candidates_due(store, project, config_))
                                report_({{"type", "candidate_schedule"},
                                         {"project", project},
                                         {"identity", identity}});
                            auto s = store.sql(
                                "SELECT d.project,d.name,d.retry_epoch,d.writer_nonce FROM "
                                "databases d "
                                "LEFT JOIN queue q ON d.project=q.project AND d.name=q.db "
                                "WHERE d.error='' AND d.role!='retired' GROUP BY d.project,d.name "
                                "ORDER BY (d.role='log'),min(q.id)");
                            while (children_.size() < static_cast<std::size_t>(config_.importers) &&
                                   s.step()) {
                                Child child{s.text(0),      s.text(1), identity,
                                            store.new_id(), s.text(3), s.number(2)};
                                auto delayed = backoff_.find({child.project, child.db});
                                if (delayed != backoff_.end() &&
                                    delayed->second.first == child.epoch &&
                                    delayed->second.second > std::chrono::steady_clock::now())
                                    continue;
                                bool running = false;
                                for (const auto &pair : children_)
                                    if (pair.second.project == child.project &&
                                        pair.second.db == child.db)
                                        running = true;
                                auto state = store.database(child.project, child.db);
                                bool archive_busy = false;
                                for (const auto &entry : children_)
                                    if (entry.second.archiver || entry.second.candidate_full)
                                        archive_busy = true;
                                const bool recovering_archive =
                                    state["mode"] == "archiving" ||
                                    (state["layout"].contains("publication") &&
                                     state["layout"]["publication"]["kind"] == "archive");
                                child.archiver =
                                    !archive_busy &&
                                    (recovering_archive ||
                                     (state["mode"] == "normal" && state["role"] != "log" &&
                                      config_.archive_due(state["layout"]) &&
                                      !fs::exists(project_directory(config_.root, project) /
                                                  (child.db + ".pending"))));
                                const bool auxiliary = child.db == "log" &&
                                                       candidates.is_object() &&
                                                       candidates.contains("job");
                                const bool allow_candidates =
                                    auxiliary &&
                                    !pending_write(project_directory(config_.root, project),
                                                   store.primary(project)) &&
                                    (candidates["job"]["kind"] != "full" || !archive_busy);
                                child.candidate_full =
                                    allow_candidates && candidates["job"]["kind"] == "full";
                                if (running || (recovering_archive && archive_busy) ||
                                    (!child.archiver && !allow_candidates &&
                                     !(state["role"] == "log" &&
                                       log_maintenance_due(state["layout"],
                                                           config_.log_retention_days)) &&
                                     state["mode"] != "publishing" &&
                                     !fs::exists(project_directory(config_.root, project) /
                                                 (child.db + ".pending")) &&
                                     import_reason(config_.import_policy,
                                                   store.pending(child.project, child.db),
                                                   wall_time_ms())
                                         .empty()))
                                    continue;
                                std::string root = config_.root.string(),
                                            epoch = std::to_string(child.epoch),
                                            owner = std::to_string(getpid()),
                                            retention = std::to_string(config_.log_retention_days);
                                std::vector<char *> args = {
                                    config_.executable.data(),
                                    const_cast<char *>("--import"),
                                    root.data(),
                                    child.project.data(),
                                    child.db.data(),
                                    epoch.data(),
                                    child.identity.data(),
                                    owner.data(),
                                    child.writer_nonce.data(),
                                    const_cast<char *>(child.archiver     ? "archive"
                                                       : allow_candidates ? "candidates"
                                                                          : "import"),
                                    retention.data(),
                                    config_.log_timezone.data(),
                                    nullptr};
                                pid_t pid;
                                int code = posix_spawn(&pid, config_.executable.c_str(), nullptr,
                                                       nullptr, args.data(), environ);
                                if (code) {
                                    if (config_.runtime)
                                        config_.runtime->count(Runtime::importer_spawn_failed);
                                    backoff_[{child.project, child.db}] = {
                                        child.epoch,
                                        std::chrono::steady_clock::now() + std::chrono::seconds(5)};
                                    mark_failed(child,
                                                "Cannot spawn importer: " + std::to_string(code) +
                                                    " (" + std::strerror(code) + ")",
                                                "spawn_error");
                                } else {
                                    child.started_ms = monotonic_ms();
                                    child.kind = child.archiver     ? 2
                                                 : allow_candidates ? (child.candidate_full ? 3 : 4)
                                                 : child.db == "log" ? 1
                                                                     : 0;
                                    if (config_.runtime)
                                        config_.runtime->count(Runtime::importer_started);
                                    children_[pid] = std::move(child);
                                }
                            }
                        } catch (const std::exception &e) {
                            std::cerr << "project scheduler " << project << ": " << e.what()
                                      << '\n';
                        }
                    }
                }
                if (config_.runtime) {
                    std::vector<Runtime::ImporterSample> samples;
                    for (const auto &entry : children_)
                        if (!entry.second.obsolete)
                            samples.push_back({static_cast<std::uint64_t>(entry.first),
                                               entry.second.started_ms, entry.second.kind,
                                               entry.second.identity});
                    config_.runtime->sample_importers(samples);
                }
                if (std::chrono::steady_clock::now() >= next_cleanup) {
                    prune_queue_snapshots(config_.root);
                    bool idle = false;
                    if (cleaning_.compare_exchange_strong(idle, true)) {
                        if (!cleaner_.submit(
                                [this] {
                                    try {
                                        cleanup();
                                    } catch (const std::exception &e) {
                                        std::cerr << "cleanup: " << e.what() << '\n';
                                    }
                                    cleaning_ = false;
                                },
                                0))
                            cleaning_ = false;
                    }
                    next_cleanup = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                }
            } catch (const std::exception &e) {
                std::cerr << "scheduler: " << e.what() << '\n';
            }
            std::unique_lock<std::mutex> lock(mutex_);
            // Short-lived importers can finish long before the idle scan.
            // Reap a full pool promptly so queued projects get the released slots.
            const bool full = children_.size() >= static_cast<std::size_t>(config_.importers);
            const auto delay = children_.empty() ? 1000 : (full ? 100 : 250);
            wake_.wait_for(lock, std::chrono::milliseconds(delay),
                           [this] { return stopping_ || rescan_ || !pauses_.empty(); });
        }
        // Persisted queue remains recoverable. Allow current bounded batches to finish, then
        // terminate.
        auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while ((!children_.empty() || !failures_.empty()) &&
               std::chrono::steady_clock::now() < until) {
            try {
                flush_failures();
                reap();
            } catch (const std::exception &e) {
                std::cerr << "reap: " << e.what() << '\n';
            }
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait_for(lock, std::chrono::milliseconds(50));
        }
        for (const auto &child : children_)
            kill(child.first, SIGTERM);
        // A stopped importer cannot process SIGTERM. Give all children one
        // shared grace period before waiting, within the supervisor's deadline.
        if (!children_.empty())
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        for (const auto &child : children_) {
            int status;
            kill(child.first, SIGKILL);
            while (waitpid(child.first, &status, 0) < 0 && errno == EINTR) {
            }
        }
        finished_ = true;
    }

  public:
    void rescan() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            rescan_ = true;
        }
        wake_.notify_one();
    }
    void pause(const std::string &project) {
        auto done = std::make_shared<std::promise<void>>();
        auto ready = done->get_future();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_)
                throw Error(503, "coordinator_stopping", "Coordinator is stopping");
            paused_.insert(project);
            pauses_.push_back({project, done});
        }
        wake_.notify_all();
        try {
            ready.get();
        } catch (...) {
            resume(project);
            throw;
        }
    }
    void resume(const std::string &project) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            paused_.erase(project);
        }
        wake_.notify_all();
    }
    void request_stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
    }
    bool finished() const { return finished_.load(); }
    explicit Imports(const Config &c, std::function<bool(json)> report)
        : config_(c), report_(std::move(report)) {
        thread_ = std::thread([this] { run(); });
    }
    ~Imports() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        thread_.join();
        cleaner_.join();
    }
};
json apply_message(const Config &config, const json &message) {
    const auto type = str(message, "type");
    if (type == "candidate_schedule")
        return schedule_candidates(config, message);
    if (type == "search_logs")
        return accept_search_counts(config, message);
    if (type == "http") {
        StorageMeasurements measurements(config.runtime.get());
        StageTimer http_timing(Runtime::coordinator_http, config.runtime.get());
        Request request{str(message, "method"),
                        str(message, "path"),
                        str(message, "body"),
                        message.value("instance", std::string()),
                        message.value("revision", std::int64_t(0)),
                        message.value("ingress_epoch", std::uint64_t(0)),
                        message.value("ingress_session", std::string()),
                        message.value("authorization", std::string())};
        require(!is_query_request(request), "Queries belong to HTTP workers");
        auto reply = execute(config, request);
        return {
            {"status", reply.status}, {"body", reply.body}, {"content_type", reply.content_type}};
    }
    if (type == "gc") {
        const auto project = str(message, "project"), name = str(message, "database");
        valid_name(project);
        valid_name(name);
        Store store(project_directory(config.root, project));
        if (store.identity() != str(message, "identity"))
            return {{"status", 200}, {"obsolete", true}};
        store.begin();
        auto layout = store.database(project, name)["layout"];
        json keep = json::array();
        for (const auto &entry : layout.value("retired", json::array())) {
            bool removed = false;
            for (const auto &id : message["removed"])
                if (id == entry["id"])
                    removed = true;
            if (!removed)
                keep.push_back(entry);
        }
        layout["retired"] = keep;
        save_layout(store, project, name, layout);
        store.commit();
        return {{"status", 200}};
    }
    require(type == "begin_archive" || type == "prepare_archive" || type == "prepare_publication" ||
                type == "claim" || type == "applied" || type == "publish" || type == "cancel" ||
                type == "failed" || type == "candidate_progress",
            "Unknown IPC operation");
    auto project = str(message, "project"), name = str(message, "database");
    valid_name(project);
    valid_name(name);
    auto id = message.at("sequence").get<std::int64_t>(),
         epoch = message.at("epoch").get<std::int64_t>();
    const auto directory = project_directory(config.root, project);
    if (!fs::exists(directory / "metadata.sqlite3"))
        return {{"status", 200}, {"obsolete", true}};
    ProjectDirectory project_directory_handle(directory);
    std::unique_ptr<ProjectGate> gate;
    if (type == "publish" || type == "cancel")
        gate = std::make_unique<ProjectGate>(project_directory_handle, type == "publish");
    Store store(directory);
    if (store.identity() != str(message, "identity"))
        return {{"status", 200}, {"obsolete", true}};
    store.begin();
    auto state = store.database(project, name);
    if (state["retry_epoch"] != epoch) {
        store.commit();
        return {{"status", 200}, {"obsolete", true}};
    }
    const auto writer_nonce = str(message, "writer_nonce");
    if (type == "claim") {
        require(writer_nonce.size() == 32 && std::all_of(writer_nonce.begin(), writer_nonce.end(),
                                                         [](char c) {
                                                             return (c >= '0' && c <= '9') ||
                                                                    (c >= 'a' && c <= 'f');
                                                         }),
                "Invalid importer identity");
        if (state["error"] != "" || state["role"] == "retired") {
            store.commit();
            return {{"status", 200}, {"obsolete", true}};
        }
        auto claim = store.sql("UPDATE databases SET writer_nonce=? WHERE project=? AND name=?");
        claim.bind(1, writer_nonce).bind(2, project).bind(3, name).step();
        store.commit();
        return {{"status", 200}};
    }
    if (state["writer_nonce"] != writer_nonce &&
        !(type == "failed" && message.contains("previous_writer") &&
          state["writer_nonce"] == message["previous_writer"])) {
        store.commit();
        return {{"status", 200}, {"obsolete", true}};
    }
    if (state["role"] == "retired" && type == "failed") {
        store.commit();
        return {{"status", 200}};
    }
    if (type == "candidate_progress") {
        require(name == "log", "Candidate progress belongs to the auxiliary writer");
        candidate_progress(store, message);
        store.commit();
        return {{"status", 200}};
    }
    std::uint64_t publication_ticket = 0;
    if (type == "begin_archive") {
        if (state["mode"] != "normal" || !config.archive_due(state["layout"]) ||
            fs::exists(directory / (name + ".pending"))) {
            store.commit();
            return {{"status", 200}, {"skipped", true}};
        }
        auto layout = state["layout"];
        layout["archive_job"] = {{"generation", state["next_generation"]},
                                 {"delta", store.new_id()},
                                 {"archive", store.new_id()},
                                 {"sequence", state["applied"]}};
        save_layout(store, project, name, layout);
        project_directory_handle.touch("reader." + name + ".g" +
                                       std::to_string(state["next_generation"].get<int>()) +
                                       ".lock");
        auto update =
            store.sql("UPDATE databases SET mode='archiving',next_generation=next_generation+1 "
                      "WHERE project=? AND name=?");
        update.bind(1, project).bind(2, name).step();
        store.commit();
        return {{"status", 200}};
    }
    if (type == "prepare_archive") {
        auto plan = archive_publication(store, state);
        auto layout = state["layout"];
        layout["publication"] = plan;
        save_layout(store, project, name, layout);
        // The frozen input contains only the acknowledged checkpoint. Later operations
        // survive in the queue and are replayed into the fresh realtime library.
        auto rebase =
            store.sql("UPDATE queue SET generation=? WHERE project=? AND db=? AND "
                      "generation=? AND kind IN ('upsert','delete','delete_ids','delete_terms')");
        rebase.bind(1, plan["generation"].get<int>())
            .bind(2, project)
            .bind(3, name)
            .bind(4, state["active_generation"].get<int>())
            .step();
        auto update = store.sql(
            "UPDATE databases SET mode='publishing',write_generation=? WHERE project=? AND name=?");
        update.bind(1, plan["generation"].get<int>()).bind(2, project).bind(3, name).step();
        store.commit();
        return {{"status", 200}, {"publication", plan}};
    }
    if (type == "failed") {
        if (state["error"] == "")
            note_import_failure(store, name, message);
        auto s = store.sql("UPDATE databases SET error=? WHERE project=? AND name=? AND error='' "
                           "AND retry_epoch=?");
        s.bind(1, str(message, "error")).bind(2, project).bind(3, name).bind(4, epoch).step();
    } else if (type == "applied") {
        require(id <= store.database(project, name)["accepted"].get<std::int64_t>(),
                "Progress exceeds accepted sequence");
        auto barrier = store.sql("SELECT 1 FROM queue WHERE project=? AND db=? AND id<=? AND kind "
                                 "IN ('publish','cancel') LIMIT 1");
        barrier.bind(1, project).bind(2, name).bind(3, id);
        require(!barrier.step(), "Progress cannot skip a control operation");
        note_import_batch(store, project, name, id, message.value("batch_elapsed_ms", 0.0));
        auto s = store.sql("DELETE FROM queue WHERE project=? AND db=? AND id<=? AND kind NOT IN "
                           "('publish','cancel')");
        s.bind(1, project).bind(2, name).bind(3, id).step();
        auto progress =
            store.sql("UPDATE databases SET applied=max(applied,?) WHERE project=? AND name=?");
        progress.bind(1, id).bind(2, project).bind(3, name).step();
        if (message.contains("log_pruned_day")) {
            require(state["role"] == "log", "Unexpected log maintenance report");
            auto layout = state["layout"];
            layout["log_pruned_day"] = message["log_pruned_day"];
            layout["log_retention_days"] = config.log_retention_days;
            save_layout(store, project, name, layout);
        }
        if (message.contains("candidate_changes") && state["role"] == "primary" &&
            message["candidate_changes"].at("generation") == state["active_generation"])
            note_candidate_changes(store, id, message["candidate_changes"]);
        if (message.contains("metrics")) {
            auto layout = state["layout"];
            layout["delta_documents"] = message["metrics"].at("documents").get<std::int64_t>();
            layout["delta_bytes"] = message["metrics"].at("bytes").get<std::int64_t>();
            save_layout(store, project, name, layout);
        }
    } else if (type == "publish") {
        if (state["layout"]["publication"]["kind"] == "reset")
            publication_ticket = change_barrier(config, store);
        finish_publication(store, project, name, str(message, "publication"));
    } else {
        auto q = store.sql("SELECT generation,kind FROM queue WHERE id=? AND project=? AND db=?");
        q.bind(1, id).bind(2, project).bind(3, name);
        require(q.step(), "Missing control operation");
        require(q.text(1) == (type == "prepare_publication" ? "publish" : "cancel"),
                "Control operation mismatch");
        auto first = store.sql("SELECT min(id) FROM queue WHERE project=? AND db=?");
        first.bind(1, project).bind(2, name);
        first.step();
        require(first.number(0) == id, "Earlier operations are not committed");
        if (type == "prepare_publication") {
            auto plan = rebuild_publication(store, state, str(message, "delta"), id);
            auto layout = state["layout"];
            layout["publication"] = plan;
            save_layout(store, project, name, layout);
            auto update =
                store.sql("UPDATE databases SET mode='publishing' WHERE project=? AND name=?");
            update.bind(1, project).bind(2, name).step();
            store.commit();
            return {{"status", 200}, {"publication", plan}};
        }
        auto layout = state["layout"];
        const auto rebuild = layout.at("rebuild");
        layout["retired"].push_back(rebuild);
        layout.erase("rebuild");
        save_layout(store, project, name, layout);
        auto update = store.sql(
            "UPDATE databases SET mode='normal',applied=max(applied,?) WHERE project=? AND name=?");
        update.bind(1, id).bind(2, project).bind(3, name).step();
        auto del = store.sql("DELETE FROM queue WHERE id=?");
        del.bind(1, id).step();
    }
    store.commit();
    if (publication_ticket)
        config.runtime->publish(publication_ticket);
    if (type == "publish")
        project_directory_handle.remove_file(name + ".pending");
    return {{"status", 200}};
}
struct IpcServer;
struct Connection {
    IpcServer *server;
    bufferevent *bev;
    bool busy = false;
};
struct Completed {
    std::shared_ptr<Connection> connection;
    std::string reply;
};
struct IpcServer {
    Config config;
    Pool writer;
    Imports imports;
    event_base *base = nullptr;
    evconnlistener *listener = nullptr;
    event *notify_event = nullptr, *timer = nullptr, *term_event = nullptr, *int_event = nullptr;
    int sockets[2] = {-1, -1};
    bool stopping = false;
    std::uint64_t last_sample_ms = 0;
    std::mutex mutex;
    std::deque<Completed> completed;
    std::map<bufferevent *, std::shared_ptr<Connection>> connections;
    explicit IpcServer(const Config &c)
        : config(c), writer(1, c.capacity), imports(c, [this](json report) {
              return writer.submit(
                  [this, report = std::move(report)] {
                      try {
                          apply_message(config, report);
                      } catch (const std::exception &e) {
                          std::cerr << "importer failure: " << e.what() << '\n';
                      }
                  },
                  1024);
          }) {
        config.pause_importers = [this](const std::string &project) { imports.pause(project); };
        config.resume_importers = [this](const std::string &project) { imports.resume(project); };
        config.wake_importers = [this] { imports.rescan(); };
    }
    ~IpcServer() {
        writer.join();
        if (listener)
            evconnlistener_free(listener);
        for (auto &pair : connections)
            bufferevent_free(pair.first);
        if (notify_event)
            event_free(notify_event);
        if (timer)
            event_free(timer);
        if (term_event)
            event_free(term_event);
        if (int_event)
            event_free(int_event);
        if (base)
            event_base_free(base);
        for (int fd : sockets)
            if (fd >= 0)
                close(fd);
    }
    static void disconnected(bufferevent *bev, short events, void *arg) {
        if (!(events & (BEV_EVENT_EOF | BEV_EVENT_ERROR | BEV_EVENT_TIMEOUT)))
            return;
        auto *raw = static_cast<Connection *>(arg);
        auto &server = *raw->server;
        auto it = server.connections.find(bev);
        if (it == server.connections.end())
            return;
        auto owner = it->second;
        owner->bev = nullptr;
        bufferevent_free(bev);
        server.connections.erase(it);
    }
    static void send_reply(Connection &c, const std::string &body) {
        if (!c.bev)
            return;
        std::uint32_t size = htonl(static_cast<std::uint32_t>(body.size()));
        bufferevent_write(c.bev, &size, sizeof(size));
        bufferevent_write(c.bev, body.data(), body.size());
        c.busy = false;
        bufferevent_enable(c.bev, EV_READ);
        if (evbuffer_get_length(bufferevent_get_input(c.bev)))
            bufferevent_trigger(c.bev, EV_READ, BEV_TRIG_DEFER_CALLBACKS);
    }
    static void input(bufferevent *bev, void *arg) {
        auto *c = static_cast<Connection *>(arg);
        auto &server = *c->server;
        if (c->busy)
            return;
        auto *input = bufferevent_get_input(bev);
        if (evbuffer_get_length(input) < 4)
            return;
        std::uint32_t size;
        evbuffer_copyout(input, &size, 4);
        size = ntohl(size);
        if (size > max_ipc_frame || size == 0) {
            disconnected(bev, BEV_EVENT_ERROR, arg);
            return;
        }
        if (evbuffer_get_length(input) < size + 4)
            return;
        evbuffer_drain(input, 4);
        std::string body(size, '\0');
        evbuffer_remove(input, body.data(), size);
        json message;
        std::string id;
        try {
            message = json::parse(body, [](int depth, json::parse_event_t, json &) {
                require(depth <= 64, "IPC nesting too deep");
                return true;
            });
            id = str(message, "rpc_id");
        } catch (const std::exception &) {
            disconnected(bev, BEV_EVENT_ERROR, arg);
            return;
        }
        auto connection = server.connections.at(bev);
        if (server.stopping && message.value("type", std::string()) == "http") {
            auto error = failure(Error(503, "coordinator_stopping", "Coordinator is stopping"));
            send_reply(*c, json({{"rpc_id", id},
                                 {"status", 503},
                                 {"body", error.body},
                                 {"content_type", error.content_type}})
                               .dump());
            return;
        }
        auto task = [&server, connection, message = std::move(message), id] {
            json reply;
            try {
                reply = apply_message(server.config, message);
            } catch (const std::exception &e) {
                auto error = failure(e);
                reply = {{"status", error.status},
                         {"body", error.body},
                         {"content_type", error.content_type}};
            } catch (...) {
                reply = {{"status", 500}};
            }
            reply["rpc_id"] = id;
            {
                std::lock_guard<std::mutex> lock(server.mutex);
                server.completed.push_back({connection, reply.dump()});
            }
            char byte = 1;
            while (write(server.sockets[1], &byte, 1) < 0 && errno == EINTR) {
            }
        };
        c->busy = true;
        bufferevent_disable(bev, EV_READ);
        if (!server.writer.submit(std::move(task), body.size())) {
            auto error =
                failure(Error(503, "coordinator_busy", "Coordinator queue full; retry later"));
            send_reply(*c, json({{"rpc_id", id},
                                 {"status", 503},
                                 {"body", error.body},
                                 {"content_type", error.content_type}})
                               .dump());
        }
    }
    static void accept(evconnlistener *, evutil_socket_t fd, sockaddr *, int, void *arg) {
        auto &server = *static_cast<IpcServer *>(arg);
        if (server.connections.size() >= 1024) {
            close(fd);
            return;
        }
        evutil_make_socket_closeonexec(fd);
        auto *bev = bufferevent_socket_new(server.base, fd,
                                           BEV_OPT_CLOSE_ON_FREE | BEV_OPT_DEFER_CALLBACKS);
        if (!bev) {
            close(fd);
            return;
        }
        auto c = std::make_shared<Connection>();
        c->server = &server;
        c->bev = bev;
        server.connections[bev] = c;
        bufferevent_setcb(bev, input, nullptr, disconnected, c.get());
        bufferevent_setwatermark(bev, EV_READ, 0, max_ipc_frame + 4);
        timeval timeout{30, 0};
        bufferevent_set_timeouts(bev, &timeout, &timeout);
        bufferevent_enable(bev, EV_READ | EV_WRITE);
    }
    void finish() {
        std::deque<Completed> ready;
        {
            std::lock_guard<std::mutex> lock(mutex);
            ready.swap(completed);
        }
        for (auto &reply : ready)
            if (reply.connection->bev)
                send_reply(*reply.connection, reply.reply);
        if (stopping && imports.finished() && writer.idle()) {
            bool pending = false;
            for (const auto &pair : connections)
                if (pair.second->busy || evbuffer_get_length(bufferevent_get_output(pair.first)))
                    pending = true;
            if (!pending)
                event_base_loopbreak(base);
        }
    }
    static void notify(evutil_socket_t fd, short, void *arg) {
        char buffer[512];
        while (read(fd, buffer, sizeof(buffer)) > 0) {
        }
        static_cast<IpcServer *>(arg)->finish();
    }
    static void stop(evutil_socket_t, short, void *arg) {
        auto &s = *static_cast<IpcServer *>(arg);
        s.stopping = true;
        s.imports.request_stop();
    }
    static void tick(evutil_socket_t, short, void *arg) {
        auto &s = *static_cast<IpcServer *>(arg);
        if (s.config.supervisor_pid && getppid() != s.config.supervisor_pid)
            stop(0, 0, arg);
        s.finish();
        const auto now = monotonic_ms();
        if (s.config.runtime && now - s.last_sample_ms >= 1000) {
            s.config.runtime->sample_coordinator(s.connections.size(), s.writer.snapshot());
            s.last_sample_ms = now;
        }
    }
};
} // namespace
int run_coordinator(const Config &config, int listener, int ready_fd) {
    int lock = open((config.root / "coordinator.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0)
        throw std::runtime_error("Cannot open coordinator lock");
    struct LockOwner {
        int fd;
        ~LockOwner() { close(fd); }
    } owner{lock};
    while (flock(lock, LOCK_EX | LOCK_NB) < 0) {
        if (errno != EWOULDBLOCK && errno != EAGAIN)
            throw std::runtime_error("Cannot lock coordinator");
        if (config.supervisor_pid && getppid() != config.supervisor_pid)
            throw std::runtime_error("Supervisor exited during startup");
        usleep(50000);
    }
    fs::create_directories(config.root / "projects");
    // A stopped/offline project may have no WAL sidecars. Establish them with a
    // coordinator-owned connection before read-only workers start using it.
    for (const auto &project : list_projects(config.root)) {
        try {
            ProjectDirectory directory(project_directory(config.root, project));
            directory.touch("publish.lock");
            ProjectGate gate(directory, true);
            Store store(project_directory(config.root, project));
            store.observe_queue_usage();
            store.identity();
            store.project(project);
            for (const auto &db : store.databases(project)) {
                if (db["role"] == "retired")
                    continue;
                std::set<int> generations{db["active_generation"].get<int>(),
                                          db["write_generation"].get<int>()};
                for (const auto *field : {"rebuild", "publication", "archive_job"})
                    if (db["layout"].contains(field))
                        generations.insert(db["layout"][field]["generation"].get<int>());
                for (int generation : generations)
                    directory.touch("reader." + db["name"].get<std::string>() + ".g" +
                                    std::to_string(generation) + ".lock");
            }
        } catch (const std::exception &e) {
            std::cerr << "project startup " << project << ": " << e.what() << '\n';
        }
    }
    config.runtime->recover();
    IpcServer server(config);
    server.base = event_base_new();
    if (!server.base)
        throw std::runtime_error("Cannot create IPC event base");
    server.listener = evconnlistener_new(server.base, IpcServer::accept, &server,
                                         LEV_OPT_CLOSE_ON_FREE, 128, listener);
    if (!server.listener)
        throw std::runtime_error("Cannot accept IPC connections");
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, server.sockets) < 0)
        throw std::runtime_error("Cannot create IPC notifications");
    for (int fd : server.sockets) {
        evutil_make_socket_nonblocking(fd);
        evutil_make_socket_closeonexec(fd);
    }
    server.notify_event =
        event_new(server.base, server.sockets[0], EV_READ | EV_PERSIST, IpcServer::notify, &server);
    event_add(server.notify_event, nullptr);
    server.timer = event_new(server.base, -1, EV_PERSIST, IpcServer::tick, &server);
    timeval interval{0, 100000};
    event_add(server.timer, &interval);
    server.term_event = evsignal_new(server.base, SIGTERM, IpcServer::stop, &server);
    event_add(server.term_event, nullptr);
    server.int_event = evsignal_new(server.base, SIGINT, IpcServer::stop, &server);
    event_add(server.int_event, nullptr);
    mark_ready(ready_fd);
    int result = event_base_dispatch(server.base);
    return result < 0 ? 1 : 0;
}
} // namespace xs
