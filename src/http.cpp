#include "storage.hpp"
#include "worker_pool.hpp"
#include "ipc.hpp"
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
        const auto worker = std::to_string(getpid());
        evhttp_add_header(headers, "X-Xunsearch-Worker", worker.c_str());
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
    static void tick(evutil_socket_t, short, void *arg) {
        auto &s = *static_cast<Server *>(arg);
        if (s.config.supervisor_pid && getppid() != s.config.supervisor_pid)
            _exit(0);
        s.finish();
    }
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
            bool query = is_query_request(request);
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
