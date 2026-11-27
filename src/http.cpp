#include "storage.hpp"
#include <event2/event.h>
#include <event2/http.h>
#include <event2/buffer.h>
#include <event2/keyvalq_struct.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <spawn.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <thread>
#include <mutex>
#include <shared_mutex>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <atomic>
#include <iostream>
extern char **environ;
namespace xs {
extern std::shared_mutex generation_mutex;
namespace {
class Pool {
    std::mutex mutex_;
    std::condition_variable changed_;
    struct Task {
        std::function<void()> call;
        std::size_t bytes;
    };
    std::deque<Task> tasks_;
    std::vector<std::thread> threads_;
    std::size_t bytes_ = 0, capacity_;
    bool stopping_ = false;

  public:
    Pool(int threads, int capacity) : capacity_(capacity) {
        try {
            for (int i = 0; i < threads; ++i)
                threads_.emplace_back([this] {
                    while (true) {
                        Task task;
                        {
                            std::unique_lock<std::mutex> lock(mutex_);
                            changed_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
                            if (tasks_.empty())
                                return;
                            task = std::move(tasks_.front());
                            tasks_.pop_front();
                            bytes_ -= task.bytes;
                        }
                        task.call();
                    }
                });
        } catch (...) {
            stop();
            for (auto &t : threads_)
                t.join();
            throw;
        }
    }
    ~Pool() { join(); }
    void join() {
        stop();
        for (auto &t : threads_)
            if (t.joinable())
                t.join();
    }
    bool submit(std::function<void()> call, std::size_t bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || tasks_.size() >= capacity_ || bytes_ + bytes > 16 * 1024 * 1024)
            return false;
        tasks_.push_back({std::move(call), bytes});
        bytes_ += bytes;
        changed_.notify_one();
        return true;
    }
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_all();
    }
};
class Imports {
    Config config_;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    struct Child {
        std::string project, db;
        std::int64_t epoch;
    };
    std::map<pid_t, Child> children_;
    std::map<std::pair<std::string, std::string>,
             std::pair<std::int64_t, std::chrono::steady_clock::time_point>>
        backoff_;
    void mark_failed(const Child &child, const std::string &message) {
        Store store(config_.root);
        auto s = store.sql("UPDATE databases SET error=? WHERE project=? AND name=? AND error='' "
                           "AND retry_epoch=?");
        s.bind(1, message).bind(2, child.project).bind(3, child.db).bind(4, child.epoch).step();
    }
    void reap() {
        for (auto it = children_.begin(); it != children_.end();) {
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
            if (pid > 0 && (!WIFEXITED(status) || WEXITSTATUS(status) != 0)) {
                auto child = it->second;
                backoff_[{child.project, child.db}] = {
                    child.epoch, std::chrono::steady_clock::now() + std::chrono::seconds(5)};
                try {
                    mark_failed(child, "Importer exited abnormally; retry after inspecting logs");
                } catch (const std::exception &e) {
                    std::cerr << "cannot persist importer failure: " << e.what() << '\n';
                }
            } else
                backoff_.erase({it->second.project, it->second.db});
            it = children_.erase(it);
        }
    }
    void cleanup() {
        // Queries pin actual paths and release this gate before performing the match.
        std::unique_lock<std::shared_mutex> lock(generation_mutex);
        const auto pinned_list = leased_indexes();
        const std::set<fs::path> pinned(pinned_list.begin(), pinned_list.end());
        std::vector<fs::path> trash;
        Store store(config_.root);
        store.begin(false);
        struct Entry {
            std::string project, db;
            std::set<int> keep;
        };
        std::vector<Entry> entries;
        auto s = store.sql(
            "SELECT project,name,active_generation,write_generation FROM databases WHERE error=''");
        while (s.step()) {
            Entry e{s.text(0),
                    s.text(1),
                    {static_cast<int>(s.number(2)), static_cast<int>(s.number(3))}};
            auto q = store.sql("SELECT DISTINCT generation FROM queue WHERE project=? AND db=?");
            q.bind(1, e.project).bind(2, e.db);
            while (q.step())
                e.keep.insert(static_cast<int>(q.number(0)));
            entries.push_back(std::move(e));
        }
        store.commit();
        for (const auto &e : entries) {
            auto dir = config_.root / "projects" / e.project / e.db;
            if (!fs::exists(dir))
                continue;
            std::vector<fs::path> children;
            for (const auto &item : fs::directory_iterator(dir))
                if (item.is_directory() && !item.is_symlink())
                    children.push_back(item.path());
            for (const auto &path : children) {
                auto name = path.filename().string();
                const bool retired = name.rfind("retired-g", 0) == 0;
                const auto numeric =
                    retired ? name.substr(8)
                            : (name.size() > 1 && name[0] == 'g' ? name.substr(1) : std::string());
                if (numeric.empty())
                    continue;
                if (!std::all_of(numeric.begin(), numeric.end(),
                                 [](char c) { return c >= '0' && c <= '9'; }))
                    continue;
                if (retired) {
                    trash.push_back(path);
                    continue;
                }
                int generation = std::stoi(numeric);
                if (!e.keep.count(generation) && !pinned.count(path)) {
                    auto retired_path = dir / ("retired-" + name);
                    fs::rename(path, retired_path);
                    trash.push_back(std::move(retired_path));
                }
            }
        }
        lock.unlock();
        for (const auto &path : trash)
            fs::remove_all(path);
    }
    void run() {
        unsigned tick = 0;
        while (true) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stopping_)
                    break;
            }
            try {
                reap();
                if (children_.size() < static_cast<std::size_t>(config_.importers)) {
                    Store store(config_.root);
                    auto s = store.sql("SELECT q.project,q.db,d.retry_epoch FROM queue q JOIN "
                                       "databases d ON d.project=q.project AND d.name=q.db WHERE "
                                       "d.error='' GROUP BY q.project,q.db ORDER BY min(q.id)");
                    while (children_.size() < static_cast<std::size_t>(config_.importers) &&
                           s.step()) {
                        Child child{s.text(0), s.text(1), s.number(2)};
                        bool running = false;
                        auto delayed = backoff_.find({child.project, child.db});
                        if (delayed != backoff_.end() && delayed->second.first == child.epoch &&
                            delayed->second.second > std::chrono::steady_clock::now())
                            continue;
                        for (const auto &pair : children_)
                            if (pair.second.project == child.project && pair.second.db == child.db)
                                running = true;
                        if (running)
                            continue;
                        std::string root = config_.root.string(),
                                    epoch = std::to_string(child.epoch);
                        std::vector<char *> args = {config_.executable.data(),
                                                    const_cast<char *>("--import"),
                                                    root.data(),
                                                    child.project.data(),
                                                    child.db.data(),
                                                    epoch.data(),
                                                    nullptr};
                        pid_t pid;
                        int code = posix_spawn(&pid, config_.executable.c_str(), nullptr, nullptr,
                                               args.data(), environ);
                        if (code) {
                            backoff_[{child.project, child.db}] = {
                                child.epoch,
                                std::chrono::steady_clock::now() + std::chrono::seconds(5)};
                            mark_failed(child, "Cannot spawn importer: " + std::to_string(code));
                        } else
                            children_[pid] = std::move(child);
                    }
                }
                if (++tick % 10 == 0)
                    cleanup();
            } catch (const std::exception &e) {
                std::cerr << "scheduler: " << e.what() << '\n';
            }
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait_for(lock, std::chrono::milliseconds(100), [this] { return stopping_; });
        }
        // Persisted queue remains recoverable. Allow current bounded batches to finish, then
        // terminate.
        auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!children_.empty() && std::chrono::steady_clock::now() < until) {
            try {
                reap();
            } catch (const std::exception &e) {
                std::cerr << "reap: " << e.what() << '\n';
            }
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait_for(lock, std::chrono::milliseconds(50));
        }
        for (const auto &child : children_)
            kill(child.first, SIGTERM);
        for (const auto &child : children_) {
            int status;
            while (waitpid(child.first, &status, 0) < 0 && errno == EINTR) {
            }
        }
    }

  public:
    explicit Imports(const Config &c) : config_(c) {
        thread_ = std::thread([this] { run(); });
    }
    ~Imports() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }
};
std::string base64(const std::string &value) {
    const char *alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    unsigned accumulator = 0;
    int bits = 0;
    for (unsigned char c : value) {
        accumulator = (accumulator << 8) | c;
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            result += alphabet[(accumulator >> bits) & 63];
        }
    }
    if (bits)
        result += alphabet[(accumulator << (6 - bits)) & 63];
    while (result.size() % 4)
        result += '=';
    return result;
}
bool same_secret(const std::string &a, const char *raw) {
    std::string b = raw ? raw : "";
    std::size_t difference = a.size() ^ b.size();
    for (std::size_t i = 0; i < a.size(); ++i)
        difference |= static_cast<unsigned char>(a[i]) ^
                      (i < b.size() ? static_cast<unsigned char>(b[i]) : 0);
    return difference == 0;
}
struct Server;
struct Pending {
    Server *server;
    std::uint64_t id;
    evhttp_request *request;
    bool closed = false, done = false;
    std::size_t output_bytes = 0;
};
struct Completion {
    std::uint64_t id;
    Reply reply;
};
struct Server {
    Config config;
    event_base *base = nullptr;
    evhttp *http = nullptr;
    evhttp_bound_socket *listener = nullptr;
    event *notify_event = nullptr, *timer = nullptr, *sigint_event = nullptr,
          *sigterm_event = nullptr;
    int sockets[2] = {-1, -1};
    Pool query_pool, control_pool;
    std::mutex completions_mutex;
    std::deque<Completion> completions;
    std::atomic<std::size_t> response_bytes{0};
    std::map<std::uint64_t, std::unique_ptr<Pending>> pending;
    std::uint64_t next = 0;
    bool stopping = false;
    std::string authorization;
    explicit Server(const Config &c)
        : config(c), query_pool(c.query_threads, c.capacity),
          control_pool(c.control_threads, c.capacity) {
        if (!config.auth_user.empty())
            authorization = "Basic " + base64(config.auth_user + ":" + config.auth_password);
    }
    ~Server() {
        query_pool.join();
        control_pool.join();
        // run_http drains workers and pending requests before destruction.
        if (sigint_event)
            event_free(sigint_event);
        if (sigterm_event)
            event_free(sigterm_event);
        if (timer)
            event_free(timer);
        if (notify_event)
            event_free(notify_event);
        if (http)
            evhttp_free(http);
        for (auto &pair : pending)
            if (pair.second->request)
                evhttp_request_free(pair.second->request);
        if (base)
            event_base_free(base);
        for (int fd : sockets)
            if (fd >= 0)
                close(fd);
    }
    void send(evhttp_request *req, const Reply &reply) {
        auto *headers = evhttp_request_get_output_headers(req);
        evhttp_add_header(headers, "Content-Type", reply.content_type.c_str());
        evhttp_add_header(headers, "X-Content-Type-Options", "nosniff");
        if (reply.status == 503)
            evhttp_add_header(headers, "Retry-After", "1");
        if (reply.status == 401)
            evhttp_add_header(headers, "WWW-Authenticate", "Basic realm=\"xunsearch2\"");
        if (stopping)
            evhttp_add_header(headers, "Connection", "close");
        auto *buffer = evbuffer_new();
        if (!buffer) {
            evhttp_send_error(req, 500, nullptr);
            return;
        }
        evbuffer_add(buffer, reply.body.data(), reply.body.size());
        evhttp_send_reply(req, reply.status, nullptr, buffer);
        evbuffer_free(buffer);
    }
    static void closed(evhttp_connection *, void *arg) {
        static_cast<Pending *>(arg)->closed = true;
    }
    static void sent(evhttp_request *req, void *arg) {
        auto *task = static_cast<Pending *>(arg);
        auto *server = task->server;
        auto id = task->id;
        evhttp_connection_set_closecb(evhttp_request_get_connection(req), nullptr, nullptr);
        task->request = nullptr;
        server->response_bytes.fetch_sub(task->output_bytes);
        server->pending.erase(id);
    }
    void finish() {
        std::deque<Completion> ready;
        {
            std::lock_guard<std::mutex> lock(completions_mutex);
            ready.swap(completions);
        }
        for (auto &result : ready) {
            auto it = pending.find(result.id);
            if (it == pending.end())
                continue;
            auto &task = *it->second;
            task.done = true;
            task.output_bytes = result.reply.body.size();
            if (!task.closed) {
                evhttp_request_set_on_complete_cb(task.request, sent, &task);
                send(task.request, result.reply);
            }
        }
        // Close callback runs before libevent detaches the owned request. Reap only on a later
        // event turn.
        for (auto it = pending.begin(); it != pending.end();) {
            if (it->second->closed && it->second->done) {
                response_bytes.fetch_sub(it->second->output_bytes);
                evhttp_request_free(it->second->request);
                it = pending.erase(it);
            } else
                ++it;
        }
        if (stopping && pending.empty())
            event_base_loopbreak(base);
    }
    static void notify(evutil_socket_t fd, short, void *arg) {
        char buf[1024];
        while (read(fd, buf, sizeof(buf)) > 0) {
        }
        static_cast<Server *>(arg)->finish();
    }
    static void tick(evutil_socket_t, short, void *arg) { static_cast<Server *>(arg)->finish(); }
    static void signal(evutil_socket_t, short, void *arg) {
        auto &server = *static_cast<Server *>(arg);
        if (server.stopping)
            return;
        server.stopping = true;
        evhttp_del_accept_socket(server.http, server.listener);
        server.listener = nullptr;
        server.query_pool.stop();
        server.control_pool.stop();
        server.finish();
    }
    static void receive(evhttp_request *req, void *arg) {
        auto &server = *static_cast<Server *>(arg);
        try {
            if (server.stopping ||
                server.pending.size() >= static_cast<std::size_t>(server.config.capacity * 2 +
                                                                  server.config.query_threads +
                                                                  server.config.control_threads)) {
                server.send(req, failure(Error(503, "server_busy",
                                               "Request capacity exceeded; retry later")));
                return;
            }
            if (!server.authorization.empty() &&
                !same_secret(
                    server.authorization,
                    evhttp_find_header(evhttp_request_get_input_headers(req), "Authorization"))) {
                server.send(req,
                            failure(Error(401, "unauthorized", "Basic authorization required")));
                return;
            }
            Request request;
            request.path = evhttp_request_get_uri(req);
            switch (evhttp_request_get_command(req)) {
            case EVHTTP_REQ_GET:
                request.method = "GET";
                break;
            case EVHTTP_REQ_PUT:
                request.method = "PUT";
                break;
            case EVHTTP_REQ_POST:
                request.method = "POST";
                break;
            case EVHTTP_REQ_PATCH:
                request.method = "PATCH";
                break;
            case EVHTTP_REQ_DELETE:
                request.method = "DELETE";
                break;
            default:
                server.send(req,
                            failure(Error(405, "method_not_allowed", "Unsupported HTTP method")));
                return;
            }
            auto *input = evhttp_request_get_input_buffer(req);
            auto size = evbuffer_get_length(input);
            if (size) {
                auto *content =
                    evhttp_find_header(evhttp_request_get_input_headers(req), "Content-Type");
                if (!content || std::string(content).rfind("application/json", 0) != 0) {
                    server.send(
                        req, failure(Error(415, "unsupported_media_type", "Use application/json")));
                    return;
                }
                request.body.resize(size);
                evbuffer_copyout(input, request.body.data(), size);
            }
            auto id = ++server.next;
            auto task = std::make_unique<Pending>();
            task->server = &server;
            task->id = id;
            task->request = req;
            auto *raw = task.get();
            server.pending[id] = std::move(task);
            bool query = request.method == "GET" ||
                         (request.method == "POST" && request.path.size() >= 7 &&
                          request.path.compare(request.path.size() - 7, 7, "/search") == 0);
            std::size_t bytes = request.body.size() + request.path.size();
            auto work = [&server, id, request = std::move(request)] {
                Reply reply;
                try {
                    reply = execute(server.config, request);
                } catch (const std::exception &e) {
                    reply = failure(e);
                } catch (...) {
                    reply = failure(Error(500, "internal_error", "Unexpected failure"));
                }
                {
                    std::lock_guard<std::mutex> lock(server.completions_mutex);
                    if (reply.body.size() > 4 * 1024 * 1024)
                        reply = failure(Error(413, "result_too_large", "Response exceeds 4 MiB"));
                    // Account for both queued completions and slow-client output buffers.
                    // Small mutation acknowledgements retain their actual acceptance status.
                    if (reply.body.size() > 65536 &&
                        server.response_bytes.load() + reply.body.size() > 32 * 1024 * 1024)
                        reply = failure(Error(503, "response_capacity",
                                              "Response byte budget exhausted; retry later"));
                    server.response_bytes.fetch_add(reply.body.size());
                    server.completions.push_back({id, std::move(reply)});
                }
                char byte = 1;
                while (write(server.sockets[1], &byte, 1) < 0 && errno == EINTR) {
                }
            };
            bool queued = false;
            try {
                queued = (query ? server.query_pool : server.control_pool)
                             .submit(std::move(work), bytes);
            } catch (...) {
                server.pending.erase(id);
                throw;
            }
            if (!queued) {
                server.pending.erase(id);
                server.send(
                    req, failure(Error(503, "server_busy", "Worker queue is full; retry later")));
                return;
            }
            // Workers only see copied input. All evhttp operations, including these, stay on the
            // event thread.
            evhttp_request_own(req);
            evhttp_connection_set_closecb(evhttp_request_get_connection(req), closed, raw);
        } catch (const std::exception &e) {
            server.send(req, failure(e));
        }
    }
};
} // namespace
int run_http(const Config &config) {
    Server server(config);
    server.base = event_base_new();
    if (!server.base)
        throw std::runtime_error("Cannot create event base");
    server.http = evhttp_new(server.base);
    if (!server.http)
        throw std::runtime_error("Cannot create HTTP server");
    evhttp_set_max_headers_size(server.http, 16384);
    evhttp_set_max_body_size(server.http, 1024 * 1024);
    evhttp_set_timeout(server.http, 30);
    evhttp_set_allowed_methods(server.http, EVHTTP_REQ_GET | EVHTTP_REQ_POST | EVHTTP_REQ_PUT |
                                                EVHTTP_REQ_DELETE | EVHTTP_REQ_PATCH);
    evhttp_set_gencb(server.http, Server::receive, &server);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, server.sockets) != 0)
        throw std::runtime_error("Cannot create notification socket");
    for (int fd : server.sockets) {
        evutil_make_socket_nonblocking(fd);
        evutil_make_socket_closeonexec(fd);
    }
    server.notify_event =
        event_new(server.base, server.sockets[0], EV_READ | EV_PERSIST, Server::notify, &server);
    event_add(server.notify_event, nullptr);
    server.timer = event_new(server.base, -1, EV_PERSIST, Server::tick, &server);
    timeval interval{0, 100000};
    event_add(server.timer, &interval);
    server.sigint_event = evsignal_new(server.base, SIGINT, Server::signal, &server);
    event_add(server.sigint_event, nullptr);
    server.sigterm_event = evsignal_new(server.base, SIGTERM, Server::signal, &server);
    event_add(server.sigterm_event, nullptr);
    server.listener = evhttp_bind_socket_with_handle(server.http, config.host.c_str(), config.port);
    if (!server.listener)
        throw std::runtime_error("Cannot bind HTTP listener");
    int fd = evhttp_bound_socket_get_fd(server.listener);
    evutil_make_socket_closeonexec(fd);
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length);
    Imports imports(config);
    std::cout << "LISTEN " << config.host << ":" << ntohs(address.sin_port) << std::endl;
    int result = event_base_dispatch(server.base);
    return result < 0 ? 1 : 0;
}
} // namespace xs
