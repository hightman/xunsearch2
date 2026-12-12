#include "ipc.hpp"
#include "runtime.hpp"
#include <sys/socket.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iostream>
namespace xs {
fs::path coordinator_socket(const fs::path &root) {
    return root / "control.sock";
}
namespace {
class Client {
    int fd_ = -1;
    std::string root_;
    void wait(short events, std::chrono::steady_clock::time_point end) {
        while (true) {
            auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 end - std::chrono::steady_clock::now())
                                 .count();
            if (remaining <= 0)
                throw std::runtime_error("IPC deadline expired");
            pollfd item{fd_, events, 0};
            int result = poll(&item, 1, static_cast<int>(remaining));
            if (result < 0 && errno == EINTR)
                continue;
            if (result == 0)
                throw std::runtime_error("IPC deadline expired");
            if (result < 0 || (item.revents & (POLLERR | POLLNVAL)))
                throw std::runtime_error("IPC unavailable");
            if (item.revents & (events | POLLHUP))
                return;
        }
    }
    void transfer(char *data, std::size_t size, bool writing,
                  std::chrono::steady_clock::time_point end) {
        while (size) {
            auto n = writing ? send(fd_, data, size, 0) : recv(fd_, data, size, 0);
            if (n < 0 && (errno == EINTR))
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                wait(writing ? POLLOUT : POLLIN, end);
                continue;
            }
            if (n <= 0)
                throw std::runtime_error("IPC connection closed");
            data += n;
            size -= static_cast<std::size_t>(n);
        }
    }

  public:
    ~Client() { reset(); }
    void reset() {
        if (fd_ >= 0)
            close(fd_);
        fd_ = -1;
        root_.clear();
    }
    json call(const fs::path &root, json message, int timeout_ms) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        if (fd_ >= 0 && root_ != root.string())
            reset();
        if (fd_ >= 0) {
            char byte;
            auto available = recv(fd_, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
            if (available == 0 ||
                (available < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                reset();
        }
        try {
            if (fd_ < 0) {
                const auto path = coordinator_socket(root).string();
                sockaddr_un address{};
                address.sun_family = AF_UNIX;
                if (path.size() >= sizeof(address.sun_path))
                    throw std::runtime_error("IPC socket path too long");
                std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
                fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
                if (fd_ < 0)
                    throw std::runtime_error("Cannot create IPC socket");
                fcntl(fd_, F_SETFD, FD_CLOEXEC);
                fcntl(fd_, F_SETFL, O_NONBLOCK);
                if (connect(fd_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0) {
                    if (errno != EINPROGRESS)
                        throw std::runtime_error("Cannot connect to coordinator");
                    wait(POLLOUT, end);
                    int error = 0;
                    socklen_t length = sizeof(error);
                    if (getsockopt(fd_, SOL_SOCKET, SO_ERROR, &error, &length) < 0 || error)
                        throw std::runtime_error("Cannot connect to coordinator");
                }
                root_ = root.string();
            }
            static std::atomic<std::uint64_t> counter{0};
            auto id = std::to_string(getpid()) + ":" + std::to_string(++counter);
            message["rpc_id"] = id;
            std::string body;
            try {
                body = message.dump();
            } catch (const json::type_error &) {
                if (message.at("type") == "http")
                    throw Error(400, "invalid_request", "Request must use valid UTF-8");
                throw;
            }
            require(body.size() <= max_ipc_frame, "IPC message too large");
            std::uint32_t size = htonl(static_cast<std::uint32_t>(body.size()));
            transfer(reinterpret_cast<char *>(&size), sizeof(size), true, end);
            transfer(body.data(), body.size(), true, end);
            transfer(reinterpret_cast<char *>(&size), sizeof(size), false, end);
            size = ntohl(size);
            if (size > max_ipc_frame)
                throw std::runtime_error("IPC response too large");
            body.resize(size);
            transfer(body.data(), size, false, end);
            auto result = json::parse(body);
            if (result.value("rpc_id", std::string()) != id)
                throw std::runtime_error("IPC response mismatch");
            return result;
        } catch (...) {
            reset();
            throw;
        }
    }
};
} // namespace
json coordinator_call(const fs::path &root, json message, int timeout_ms) {
    thread_local Client client;
    try {
        return client.call(root, std::move(message), timeout_ms);
    } catch (const Error &) {
        throw;
    } catch (const std::exception &error) {
        // Only report fixed transport diagnostics, never reply text or payloads.
        const char *reason = "Invalid IPC response or local processing failure";
        for (const char *known :
             {"IPC deadline expired", "IPC unavailable", "IPC connection closed",
              "IPC socket path too long", "Cannot create IPC socket",
              "Cannot connect to coordinator", "IPC response too large", "IPC response mismatch"})
            if (std::strcmp(error.what(), known) == 0) {
                reason = known;
                break;
            }
        std::cerr << "coordinator IPC [" << getpid() << "]: " << reason << '\n';
        throw Error(503, "coordinator_unavailable",
                    "Coordinator unavailable; a sent write may have been accepted. Requests are "
                    "not automatically replayed.");
    }
}
Reply forward_request(const Config &config, const Request &request) {
    StageTimer timing(Runtime::http_ipc, config.runtime.get());
    auto result = coordinator_call(config.root, {{"type", "http"},
                                                 {"method", request.method},
                                                 {"path", request.path},
                                                 {"body", request.body},
                                                 {"instance", request.instance},
                                                 {"revision", request.revision},
                                                 {"ingress_epoch", request.ingress_epoch},
                                                 {"ingress_session", request.ingress_session},
                                                 {"authorization", request.authorization}});
    return {result.at("status").get<int>(), result.at("body").get<std::string>(),
            result.at("content_type").get<std::string>()};
}
void report_import(const fs::path &root, const std::string &project, const std::string &db,
                   const std::string &kind, std::int64_t id, std::int64_t epoch,
                   const std::string &identity, const std::string &writer_nonce,
                   const std::string &error, const std::string &failure_type) {
    auto result = coordinator_call(root, {{"type", kind},
                                          {"project", project},
                                          {"database", db},
                                          {"sequence", id},
                                          {"epoch", epoch},
                                          {"identity", identity},
                                          {"writer_nonce", writer_nonce},
                                          {"error", error},
                                          {"failure_type", failure_type}});
    if (result.value("status", 500) != 200)
        throw std::runtime_error("Coordinator rejected importer progress");
}
void mark_ready(int fd) {
    char ready = 1;
    while (write(fd, &ready, 1) < 0 && errno == EINTR) {
    }
    close(fd);
}
} // namespace xs
