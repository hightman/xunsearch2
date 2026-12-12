#include "storage.hpp"
#include "index_storage.hpp"
#include "runtime.hpp"
#include "process_title.hpp"
#include <event2/bufferevent.h>
#include <sys/file.h>
#include "worker_pool.hpp"
#include "ipc.hpp"
#include "search_log.hpp"
#include "scws_context.hpp"
#include "authorization.hpp"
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
namespace {
bool json_content_type(const char *header) {
    if (!header)
        return false;
    std::string type(header);
    if (auto end = type.find(';'); end != type.npos)
        type.resize(end);
    const auto start = type.find_first_not_of(" \t");
    if (start == type.npos)
        return false;
    type = type.substr(start, type.find_last_not_of(" \t") - start + 1);
    return evutil_ascii_strcasecmp(type.c_str(), "application/json") == 0;
}
struct Server;
struct Ingress {
    Server *server;
    bufferevent *outer = nullptr;
    std::uint64_t epoch = 0;
    bool reading = false;
    std::size_t output_pending = 0;
    event *flush_event = nullptr;
    evbuffer_cb_entry *flush_callback = nullptr;
};
struct Pending {
    Server *server;
    std::uint64_t id;
    evhttp_request *request;
    bool closed = false, done = false;
    std::size_t output_bytes = 0;
    std::shared_ptr<QueryBudget> budget;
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
          *sigterm_event = nullptr, *retire_event = nullptr;
    int sockets[2] = {-1, -1};
    SearchLogClient search_logs;
    Pool query_pool, control_pool;
    std::mutex completions_mutex;
    std::deque<Completion> completions;
    std::atomic<std::size_t> response_bytes{0};
    std::map<std::uint64_t, std::unique_ptr<Pending>> pending;
    std::uint64_t next = 0, last_sample_ms = 0, last_cache_cleanup_ms = 0;
    std::atomic<bool> cache_cleanup_pending{false};
    bool stopping = false;
    std::map<bufferevent *, Ingress *> ingress;
    explicit Server(const Config &c)
        : config(c), search_logs(c), query_pool(c.query_threads, c.capacity),
          control_pool(c.control_threads, c.capacity) {}
    ~Server() {
        query_pool.join();
        control_pool.join();
        // run_http drains workers and pending requests before destruction.
        if (sigint_event)
            event_free(sigint_event);
        if (sigterm_event)
            event_free(sigterm_event);
        if (retire_event)
            event_free(retire_event);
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
    static bufferevent_filter_result filter_input(evbuffer *source, evbuffer *target,
                                                  ev_ssize_t limit, bufferevent_flush_mode,
                                                  void *arg) {
        auto &input = *static_cast<Ingress *>(arg);
        auto count = evbuffer_get_length(source);
        if (limit >= 0)
            count = std::min(count, static_cast<std::size_t>(limit));
        if (!count)
            return BEV_NEED_MORE;
        if (!input.reading) {
            input.epoch = input.server->config.runtime->committed();
            input.reading = true;
        }
        return evbuffer_remove_buffer(source, target, count) >= 0 ? BEV_OK : BEV_ERROR;
    }
    static bufferevent_filter_result filter_output(evbuffer *source, evbuffer *target, ev_ssize_t,
                                                   bufferevent_flush_mode, void *arg) {
        auto &input = *static_cast<Ingress *>(arg);
        // evhttp treats an empty outer output buffer as a completed response. Retain
        // its chains until the socket has drained the referenced bytes as well.
        if (input.output_pending) {
            if (evbuffer_get_length(target))
                return BEV_NEED_MORE;
            if (evbuffer_drain(source, input.output_pending) < 0)
                return BEV_ERROR;
            input.output_pending = 0;
        }
        const auto count = evbuffer_get_length(source);
        if (!count)
            return BEV_OK;
        if (evbuffer_add_buffer_reference(target, source) < 0)
            return BEV_ERROR;
        input.output_pending = count;
        return BEV_NEED_MORE;
    }
    static void flush_output(evutil_socket_t, short, void *arg) {
        auto *input = static_cast<Ingress *>(arg);
        bufferevent_flush(input->outer, EV_WRITE, BEV_NORMAL);
    }
    static void output_added(evbuffer *, const evbuffer_cb_info *info, void *arg) {
        if (!info->n_added)
            return;
        auto *input = static_cast<Ingress *>(arg);
        const timeval immediate{0, 0};
        evtimer_add(input->flush_event, &immediate);
    }
    static void free_ingress(void *arg) {
        auto *input = static_cast<Ingress *>(arg);
        if (input->flush_callback)
            evbuffer_remove_cb_entry(bufferevent_get_output(input->outer), input->flush_callback);
        if (input->flush_event)
            event_free(input->flush_event);
        input->server->ingress.erase(input->outer);
        delete input;
    }
    static bufferevent *make_connection(event_base *base, void *arg) {
        auto &server = *static_cast<Server *>(arg);
        auto *underlying = bufferevent_socket_new(base, -1, BEV_OPT_CLOSE_ON_FREE);
        if (!underlying)
            return nullptr;
        auto *input = new Ingress{&server};
        auto *outer = bufferevent_filter_new(underlying, filter_input, filter_output,
                                             BEV_OPT_CLOSE_ON_FREE | BEV_OPT_DEFER_CALLBACKS,
                                             free_ingress, input);
        if (!outer) {
            delete input;
            bufferevent_free(underlying);
            return nullptr;
        }
        input->outer = outer;
        // evhttp can enqueue protocol errors before enabling writes. A deferred
        // flush also covers those replies, which do not call Server::send().
        input->flush_event = evtimer_new(base, flush_output, input);
        if (!input->flush_event) {
            bufferevent_free(outer);
            return nullptr;
        }
        input->flush_callback = evbuffer_add_cb(bufferevent_get_output(outer), output_added, input);
        if (!input->flush_callback) {
            bufferevent_free(outer);
            return nullptr;
        }
        server.ingress.emplace(outer, input);
        return outer;
    }
    void notify_completion() {
        char byte = 1;
        while (write(sockets[1], &byte, 1) < 0 && errno == EINTR) {
        }
    }
    void enqueue_completion(Completion result) {
        {
            std::lock_guard<std::mutex> lock(completions_mutex);
            completions.push_back(std::move(result));
        }
        notify_completion();
    }
    void replace_reply(Reply &reply, Reply replacement) {
        response_bytes.fetch_sub(reply.body.size());
        response_bytes.fetch_add(replacement.body.size());
        reply = std::move(replacement);
    }
    void send(evhttp_request *req, const Reply &reply) {
        auto *headers = evhttp_request_get_output_headers(req);
        evhttp_add_header(headers, "Content-Type", reply.content_type.c_str());
        evhttp_add_header(headers, "X-Content-Type-Options", "nosniff");
        const auto worker = std::to_string(getpid());
        evhttp_add_header(headers, "X-Xunsearch-Worker", worker.c_str());
        if (reply.status == 503)
            evhttp_add_header(headers, "Retry-After", "1");
        if (reply.status == 401)
            evhttp_add_header(headers, "WWW-Authenticate",
                              "Basic realm=\"xunsearch2\", charset=\"UTF-8\"");
        if (stopping)
            evhttp_add_header(headers, "Connection", "close");
        auto *buffer = evbuffer_new();
        if (!buffer) {
            config.runtime->response(500);
            evhttp_send_error(req, 500, nullptr);
            return;
        }
        if (evbuffer_add(buffer, reply.body.data(), reply.body.size()) < 0) {
            evbuffer_free(buffer);
            config.runtime->response(500);
            evhttp_send_error(req, 500, nullptr);
            return;
        }
        if (reply.status == 200 && !reply.search_log.is_null())
            search_logs.record(reply.search_log);
        config.runtime->response(reply.status);
        evhttp_send_reply(req, reply.status, nullptr, buffer);
        evbuffer_free(buffer);
    }
    static void closed(evhttp_connection *, void *arg) {
        auto &task = *static_cast<Pending *>(arg);
        if (!task.closed)
            task.server->config.runtime->count(Runtime::http_disconnected);
        task.closed = true;
        if (task.budget)
            task.budget->cancelled.store(true);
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
    void expire_queries() {
        std::vector<std::uint64_t> expired;
        const auto now = monotonic_ms();
        for (auto &entry : pending) {
            auto &task = *entry.second;
            if (task.budget && !task.done && (task.closed || now >= task.budget->deadline))
                expired.push_back(entry.first);
        }
        for (auto id : expired) {
            auto it = pending.find(id);
            if (it == pending.end())
                continue;
            auto &task = *it->second;
            task.budget->cancelled.store(true);
            task.done = true;
            if (!task.closed) {
                auto reply = failure(Error(504, "query_timeout", "Query deadline exceeded"));
                task.output_bytes = reply.body.size();
                response_bytes.fetch_add(task.output_bytes);
                evhttp_request_set_on_complete_cb(task.request, sent, &task);
                send(task.request, reply);
            }
        }
    }
    void finish() {
        expire_queries();
        std::deque<Completion> ready;
        {
            std::lock_guard<std::mutex> lock(completions_mutex);
            ready.swap(completions);
        }
        for (auto &result : ready) {
            auto it = pending.find(result.id);
            if (it == pending.end() || it->second->done) {
                config.runtime->count(Runtime::discarded_results);
                response_bytes.fetch_sub(result.reply.body.size());
                continue;
            }
            auto &task = *it->second;
            auto scope = result.reply.scope;
            if (!task.closed && scope) {
                if (flock(scope->fd, LOCK_SH | LOCK_NB) < 0) {
                    if (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR) {
                        std::lock_guard<std::mutex> lock(completions_mutex);
                        completions.push_back(std::move(result));
                        continue;
                    }
                    replace_reply(result.reply,
                                  failure(Error(503, "project_index_unavailable",
                                                "Cannot validate result publication")));
                    scope.reset();
                } else if (config.runtime->changed() != scope->observed) {
                    flock(scope->fd, LOCK_UN);
                    auto validation = std::make_shared<Completion>(std::move(result));
                    auto budget = task.budget;
                    bool queued = false;
                    try {
                        queued = query_pool.submit(
                            [this, validation, budget] {
                                try {
                                    QueryExecution execution(config, Pool::thread_index(), budget);
                                    query_checkpoint();
                                    validation->reply.scope =
                                        refresh_scope(config, *validation->reply.scope);
                                    query_checkpoint();
                                } catch (const std::exception &e) {
                                    replace_reply(validation->reply, failure(e));
                                }
                                enqueue_completion(std::move(*validation));
                            },
                            validation->reply.body.size());
                    } catch (...) {
                    }
                    if (queued)
                        continue;
                    result = std::move(*validation);
                    replace_reply(result.reply,
                                  failure(Error(503, "server_busy",
                                                "Result validation queue is full; retry later")));
                    scope.reset();
                }
            }
            task.done = true;
            task.output_bytes = result.reply.body.size();
            if (!task.closed) {
                evhttp_request_set_on_complete_cb(task.request, sent, &task);
                send(task.request, result.reply);
            }
            if (scope)
                flock(scope->fd, LOCK_UN);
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
        bool output_pending = false;
        for (const auto &entry : ingress) {
            auto *underlying = bufferevent_get_underlying(entry.first);
            output_pending |=
                entry.second->output_pending != 0 ||
                evbuffer_get_length(bufferevent_get_output(entry.first)) != 0 ||
                (underlying && evbuffer_get_length(bufferevent_get_output(underlying)) != 0);
        }
        if (stopping && pending.empty() && !output_pending && query_pool.idle() &&
            control_pool.idle())
            event_base_loopbreak(base);
    }
    static void notify(evutil_socket_t fd, short, void *arg) {
        char buf[1024];
        while (read(fd, buf, sizeof(buf)) > 0) {
        }
        static_cast<Server *>(arg)->finish();
    }
    static void tick(evutil_socket_t, short, void *arg) {
        auto &s = *static_cast<Server *>(arg);
        if (s.config.supervisor_pid && getppid() != s.config.supervisor_pid)
            _exit(0);
        if (s.config.worker_watch >= 0 && s.config.runtime->retirement(s.config.worker_watch) == 2)
            s.begin_drain();
        s.finish();
        const auto now = monotonic_ms();
        if (!s.stopping && now - s.last_cache_cleanup_ms >= 5000 &&
            (cached_scws2_sources() || has_idle_index_readers()) &&
            !s.cache_cleanup_pending.exchange(true)) {
            s.last_cache_cleanup_ms = now;
            bool queued = false;
            try {
                queued = s.query_pool.submit(
                    [&s] {
                        try {
                            auto budget = std::make_shared<QueryBudget>(5000);
                            QueryExecution execution(s.config, Pool::thread_index(), budget);
                            prune_index_readers();
                            prune_scws2_sources();
                        } catch (...) {
                        }
                        s.cache_cleanup_pending.store(false);
                    },
                    0);
            } catch (...) {
            }
            if (!queued)
                s.cache_cleanup_pending.store(false);
        }
        if (now - s.last_sample_ms >= 1000 && s.config.worker_watch >= 0) {
            s.config.runtime->sample_worker(s.config.worker_watch, s.config.worker_slot,
                                            s.pending.size(), s.response_bytes.load(),
                                            s.ingress.size(), s.query_pool.snapshot(),
                                            s.control_pool.snapshot(), cached_scws2_sources());
            s.last_sample_ms = now;
        }
    }
    void begin_drain() {
        if (stopping)
            return;
        stopping = true;
        set_process_title("http worker " + std::to_string(config.worker_slot + 1) + " draining");
        if (listener) {
            evhttp_del_accept_socket(http, listener);
            listener = nullptr;
        }
        // Admission is closed, but existing requests may still enqueue internal
        // result validation. Keep pools available until those requests drain.
    }
    static void signal(evutil_socket_t number, short, void *arg) {
        auto &server = *static_cast<Server *>(arg);
        if (number == SIGUSR1) {
            if (!server.stopping && server.config.worker_watch >= 0)
                server.config.runtime->retire_worker(server.config.worker_watch, 1);
            return;
        }
        server.begin_drain();
        server.finish();
    }
    static void receive(evhttp_request *req, void *arg) {
        auto &server = *static_cast<Server *>(arg);
        server.config.runtime->count(Runtime::http_received);
        try {
            if (server.config.worker_watch >= 0 &&
                server.config.runtime->retirement(server.config.worker_watch) == 2)
                server.begin_drain();
            Request request;
            auto *bev = evhttp_connection_get_bufferevent(evhttp_request_get_connection(req));
            auto captured = server.ingress.find(bev);
            if (captured == server.ingress.end())
                throw std::runtime_error("Missing HTTP ingress state");
            auto &input_state = *captured->second;
            request.ingress_epoch = input_state.epoch;
            request.ingress_session = server.config.runtime->session;
            // Buffered pipelining retains the older admission boundary conservatively.
            if (evbuffer_get_length(bufferevent_get_input(bev)) == 0 &&
                evbuffer_get_length(bufferevent_get_input(bufferevent_get_underlying(bev))) == 0)
                input_state.reading = false;
            // A bounded, shared-memory-only status read remains available even
            // when both task pools are saturated. Draining keepalives still reject.
            if (!server.stopping && evhttp_request_get_command(req) == EVHTTP_REQ_GET &&
                std::string(evhttp_request_get_uri(req)) == "/status") {
                Request probe;
                if (const auto *header =
                        evhttp_find_header(evhttp_request_get_input_headers(req), "Authorization"))
                    probe.authorization = header;
                if (probe.authorization.size() > 4096)
                    throw Error(401, "unauthorized", "Authorization header exceeds its limit");
                authorize_service(server.config, probe);
                // Reserve a bounded extra set of output slots so saturated query
                // tasks cannot hide status, while slow readers cannot retain an
                // unlimited number of diagnostic responses.
                const auto capacity = static_cast<std::size_t>(server.config.capacity * 2 +
                                                               server.config.query_threads +
                                                               server.config.control_threads + 64);
                if (server.pending.size() >= capacity) {
                    server.send(req, failure(Error(503, "server_busy",
                                                   "Diagnostic output slots are full")));
                    return;
                }
                auto reply = Reply::data(200, server.config.runtime->diagnostics(server.config));
                {
                    std::lock_guard<std::mutex> lock(server.completions_mutex);
                    if (server.response_bytes.load() + reply.body.size() > 32 * 1024 * 1024) {
                        server.send(req, failure(Error(503, "response_capacity",
                                                       "Response byte budget exhausted")));
                        return;
                    }
                    server.response_bytes.fetch_add(reply.body.size());
                }
                const auto id = ++server.next;
                auto task = std::make_unique<Pending>();
                task->server = &server;
                task->id = id;
                task->request = req;
                task->done = true;
                task->output_bytes = reply.body.size();
                auto *raw = task.get();
                server.pending[id] = std::move(task);
                evhttp_request_own(req);
                evhttp_connection_set_closecb(evhttp_request_get_connection(req), closed, raw);
                evhttp_request_set_on_complete_cb(req, sent, raw);
                server.send(req, reply);
                return;
            }
            if (server.stopping) {
                server.send(req,
                            failure(Error(503, "server_busy", "Worker is draining; retry later")));
                return;
            }
            if (server.pending.size() >= static_cast<std::size_t>(server.config.capacity * 2 +
                                                                  server.config.query_threads +
                                                                  server.config.control_threads)) {
                server.send(req, failure(Error(503, "server_busy",
                                               "Request capacity exceeded; retry later")));
                return;
            }
            if (auto *header =
                    evhttp_find_header(evhttp_request_get_input_headers(req), "Authorization")) {
                request.authorization = header;
                if (request.authorization.size() > 4096) {
                    server.send(req, failure(Error(401, "unauthorized",
                                                   "Authorization header exceeds its limit")));
                    return;
                }
            }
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
            if (request.method == "GET" && request.path == "/health/logging") {
                try {
                    authorize_service(server.config, request);
                } catch (const std::exception &e) {
                    server.send(req, failure(e));
                    return;
                }
                server.send(req, Reply::data(200, server.search_logs.statistics()));
                return;
            }
            auto *input = evhttp_request_get_input_buffer(req);
            auto size = evbuffer_get_length(input);
            if (size) {
                auto *content =
                    evhttp_find_header(evhttp_request_get_input_headers(req), "Content-Type");
                if (!json_content_type(content)) {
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
            bool query = is_query_request(request);
            if (query && server.config.query_timeout_ms > 0)
                request.query_budget =
                    std::make_shared<QueryBudget>(server.config.query_timeout_ms);
            raw->budget = request.query_budget;
            std::size_t bytes =
                request.body.size() + request.path.size() + request.authorization.size();
            auto work = [&server, id, request = std::move(request)] {
                Reply reply;
                try {
                    QueryExecution execution(server.config, Pool::thread_index(),
                                             request.query_budget);
                    query_checkpoint();
                    reply = execute(server.config, request);
                    query_checkpoint();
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
int run_http(const Config &config, int listener, int ready_fd) {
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
    evhttp_set_bevcb(server.http, Server::make_connection, &server);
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
    server.retire_event = evsignal_new(server.base, SIGUSR1, Server::signal, &server);
    event_add(server.retire_event, nullptr);
    server.listener = evhttp_accept_socket_with_handle(server.http, listener);
    if (!server.listener)
        throw std::runtime_error("Cannot bind HTTP listener");
    int fd = evhttp_bound_socket_get_fd(server.listener);
    evutil_make_socket_closeonexec(fd);
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length);
    mark_ready(ready_fd);
    int result = event_base_dispatch(server.base);
    return result < 0 ? 1 : 0;
}
} // namespace xs
