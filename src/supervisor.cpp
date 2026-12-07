#include "core.hpp"
#include "runtime.hpp"
#include "ipc.hpp"
#include "scws_context.hpp"
#include "process_title.hpp"
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <cstring>
#include <map>
#include <iostream>
#include <fstream>
#include <chrono>
namespace xs {
namespace {
volatile sig_atomic_t stopping = 0;
void stop_master(int) {
    stopping = 1;
}
struct Child {
    bool coordinator;
    int slot;
    int watch = -1;
    bool retiring = false, kill_sent = false;
    std::uint64_t retire_deadline = 0;
};
struct Master {
    Config config;
    int root_lock, tcp = -1, ipc = -1;
    bool owns_socket = false, owns_registry = false;
    std::map<pid_t, Child> children;
    explicit Master(const Config &c, int lock) : config(c), root_lock(lock) {
        config.runtime = std::make_shared<Runtime>();
    }
    ~Master() {
        shutdown();
        if (tcp >= 0)
            close(tcp);
        if (ipc >= 0)
            close(ipc);
        std::error_code error;
        if (owns_socket)
            fs::remove(coordinator_socket(config.root), error);
        if (owns_registry)
            fs::remove(config.root / "processes.json", error);
    }
    void bind() {
        tcp = socket(AF_INET, SOCK_STREAM, 0);
        if (tcp < 0)
            throw std::runtime_error("Cannot create HTTP listener");
        fcntl(tcp, F_SETFD, FD_CLOEXEC);
        fcntl(tcp, F_SETFL, O_NONBLOCK);
        int yes = 1;
        setsockopt(tcp, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(config.port);
        inet_pton(AF_INET, config.host.c_str(), &address.sin_addr);
        auto bind_end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (::bind(tcp, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0) {
            if (errno != EADDRINUSE || std::chrono::steady_clock::now() >= bind_end || stopping)
                throw std::runtime_error("Cannot bind HTTP listener");
            usleep(50000);
        }
        if (listen(tcp, 128) < 0)
            throw std::runtime_error("Cannot listen on HTTP socket");
        socklen_t length = sizeof(address);
        getsockname(tcp, reinterpret_cast<sockaddr *>(&address), &length);
        config.port = ntohs(address.sin_port);
        ipc = socket(AF_UNIX, SOCK_STREAM, 0);
        if (ipc < 0)
            throw std::runtime_error("Cannot create coordinator listener");
        fcntl(ipc, F_SETFD, FD_CLOEXEC);
        fcntl(ipc, F_SETFL, O_NONBLOCK);
        const auto path = coordinator_socket(config.root).string();
        sockaddr_un local{};
        local.sun_family = AF_UNIX;
        if (path.size() >= sizeof(local.sun_path))
            throw std::runtime_error("Data path is too long for a Unix socket");
        std::memcpy(local.sun_path, path.c_str(), path.size() + 1);
        const auto status = fs::symlink_status(path);
        if (fs::exists(status)) {
            if (!fs::is_socket(status))
                throw std::runtime_error(
                    "Coordinator socket path is occupied by a non-socket file");
            unlink(path.c_str());
        }
        if (::bind(ipc, reinterpret_cast<sockaddr *>(&local), sizeof(local)) < 0 ||
            listen(ipc, 128) < 0)
            throw std::runtime_error("Cannot bind coordinator listener");
        owns_socket = true;
    }
    void registry() noexcept {
        try {
            json state = {{"master", getpid()},
                          {"coordinator", nullptr},
                          {"workers", json::array()},
                          {"draining_workers", json::array()}};
            for (const auto &child : children)
                if (child.second.coordinator)
                    state["coordinator"] = child.first;
                else if (child.second.retiring)
                    state["draining_workers"].push_back(child.first);
                else
                    state["workers"].push_back(child.first);
            auto path = config.root / "processes.json.tmp";
            {
                std::ofstream file(path);
                file << state.dump() << '\n';
                if (!file)
                    throw std::runtime_error("Cannot write process registry");
            }
            fs::rename(path, config.root / "processes.json");
            owns_registry = true;
        } catch (const std::exception &e) {
            std::cerr << "process registry: " << e.what() << '\n';
        }
    }
    void expire_draining() {
        const auto now = monotonic_ms();
        for (auto &entry : children) {
            auto &role = entry.second;
            if (!role.retiring || role.kill_sent || now < role.retire_deadline)
                continue;
            std::cerr << "draining HTTP worker deadline expired; killing (PID:" << entry.first
                      << ")\n";
            kill(-entry.first, SIGKILL);
            role.kill_sent = true;
            config.runtime->count(Runtime::forced_worker_kills);
        }
    }
    void start(Child role) {
        if (!role.coordinator) {
            bool used[Runtime::worker_watch_count]{};
            for (const auto &child : children)
                if (child.second.watch >= 0)
                    used[child.second.watch] = true;
            role.watch = -1;
            for (unsigned i = 0; i < Runtime::worker_watch_count; ++i)
                if (!used[i]) {
                    role.watch = static_cast<int>(i);
                    break;
                }
            if (role.watch < 0)
                throw std::runtime_error("HTTP worker watch capacity exhausted");
            role.retiring = role.kill_sent = false;
            role.retire_deadline = 0;
            config.runtime->reset_worker(role.watch);
        }
        int ready[2];
        if (pipe(ready) < 0)
            throw std::runtime_error("Cannot create startup pipe");
        for (int fd : ready)
            fcntl(fd, F_SETFD, FD_CLOEXEC);
        const auto parent = getpid();
        pid_t pid = fork();
        if (pid < 0) {
            close(ready[0]);
            close(ready[1]);
            throw std::runtime_error("Cannot fork service process");
        }
        if (pid == 0) {
            close(ready[0]);
            close(root_lock);
            setpgid(0, 0);
            signal(SIGTERM, SIG_DFL);
            signal(SIGINT, SIG_DFL);
            Config child = config;
            child.coordinator = role.coordinator;
            child.supervisor_pid = parent;
            child.worker_watch = role.watch;
            child.worker_slot = role.slot;
            int result = 1;
            try {
                set_process_title(role.coordinator
                                      ? "write coordinator"
                                      : "http worker " + std::to_string(role.slot + 1));
                if (role.coordinator) {
                    close(tcp);
                    result = run_coordinator(child, ipc, ready[1]);
                } else {
                    close(ipc);
                    initialize_scws2();
                    result = run_http(child, tcp, ready[1]);
                }
            } catch (const Xapian::Error &e) {
                std::cerr << "child: " << e.get_description() << '\n';
            } catch (const std::exception &e) {
                std::cerr << "child: " << e.what() << '\n';
            }
            _exit(result);
        }
        close(ready[1]);
        setpgid(pid, pid);
        children[pid] = role;
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(12);
        bool success = false;
        while (!stopping && std::chrono::steady_clock::now() < end) {
            expire_draining(); // Enforce old-worker deadlines even during replacement startup.
            pollfd item{ready[0], POLLIN, 0};
            int result = poll(&item, 1, 100);
            if (result < 0 && errno == EINTR)
                continue;
            if (result > 0 && (item.revents & (POLLIN | POLLHUP))) {
                char value;
                success = read(ready[0], &value, 1) == 1;
                break;
            }
        }
        close(ready[0]);
        if (!success) {
            kill(-pid, SIGKILL);
            int status;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            children.erase(pid);
            registry();
            throw std::runtime_error("Service process did not become ready");
        }
        registry();
    }
    void shutdown_role(bool coordinator) {
        for (const auto &child : children)
            if (child.second.coordinator == coordinator)
                kill(child.first, SIGTERM);
        const auto end =
            std::chrono::steady_clock::now() + std::chrono::seconds(coordinator ? 8 : 12);
        while (std::chrono::steady_clock::now() < end) {
            bool any = false;
            for (auto it = children.begin(); it != children.end();) {
                if (it->second.coordinator != coordinator) {
                    ++it;
                    continue;
                }
                int status;
                auto result = waitpid(it->first, &status, WNOHANG);
                if (result == it->first || (result < 0 && errno == ECHILD)) {
                    kill(-it->first, SIGKILL);
                    it = children.erase(it);
                } else {
                    any = true;
                    ++it;
                }
            }
            if (!any)
                return;
            usleep(20000);
        }
        for (auto it = children.begin(); it != children.end();) {
            if (it->second.coordinator != coordinator) {
                ++it;
                continue;
            }
            kill(-it->first, SIGKILL);
            int status;
            while (waitpid(it->first, &status, 0) < 0 && errno == EINTR) {
            }
            it = children.erase(it);
        }
    }
    void shutdown() {
        if (children.empty())
            return;
        shutdown_role(false);
        shutdown_role(true);
    }
    int run() {
        bind();
        set_process_title("master " + config.host + ":" + std::to_string(config.port));
        start({true, 0});
        for (int i = 0; i < config.workers; ++i)
            start({false, i});
        std::cout << "LISTEN " << config.host << ":" << config.port << std::endl;
        struct Restart {
            Child role;
            std::chrono::steady_clock::time_point due;
            int attempts = 0;
        };
        std::vector<Restart> restarts;
        while (!stopping) {
            for (auto it = children.begin(); it != children.end();) {
                int status;
                pid_t pid = waitpid(it->first, &status, WNOHANG);
                if (pid == 0 || (pid < 0 && errno == EINTR)) {
                    ++it;
                    continue;
                }
                auto role = it->second;
                auto old = it->first;
                if (role.watch >= 0)
                    config.runtime->clear_worker(role.watch);
                it = children.erase(it);
                kill(-old, SIGKILL);
                if (role.retiring) {
                    std::cerr << "draining HTTP worker exited (PID:" << old << ")\n";
                    registry();
                    continue;
                }
                config.runtime->count(role.coordinator ? Runtime::coordinator_restarts
                                                       : Runtime::worker_restarts);
                std::cerr << (role.coordinator ? "coordinator" : "HTTP worker")
                          << " exited; restarting\n";
                registry();
                restarts.push_back(
                    {role, std::chrono::steady_clock::now() + std::chrono::milliseconds(100), 0});
            }
            auto draining = std::count_if(children.begin(), children.end(),
                                          [](const auto &child) { return child.second.retiring; });
            const auto now = monotonic_ms();
            expire_draining();
            for (auto &entry : children) {
                auto &role = entry.second;
                if (role.coordinator)
                    continue;
                if (role.retiring) {
                    continue;
                }
                if (draining >= config.workers)
                    continue; // Bound retired processes; do not multiply stuck workers.
                if (config.runtime->retirement(role.watch) != 1 &&
                    !config.runtime->worker_overdue(role.watch, now))
                    continue;
                role.retiring = true;
                config.runtime->count(Runtime::worker_retirements);
                role.retire_deadline = now + config.worker_drain_ms;
                config.runtime->retire_worker(role.watch, 2);
                ++draining;
                std::cerr << "HTTP worker retiring; replacement scheduled (PID:" << entry.first
                          << ", DRAIN_MS:" << config.worker_drain_ms << ")\n";
                restarts.push_back({{false, role.slot}, std::chrono::steady_clock::now(), 0});
                registry();
            }
            for (auto it = restarts.begin(); it != restarts.end() && !stopping;) {
                if (it->due > std::chrono::steady_clock::now()) {
                    ++it;
                    continue;
                }
                try {
                    start(it->role);
                    it = restarts.erase(it);
                } catch (const std::exception &e) {
                    if (stopping)
                        break;
                    config.runtime->count(Runtime::restart_failures);
                    std::cerr << "restart failed; retrying: " << e.what() << '\n';
                    it->due = std::chrono::steady_clock::now() +
                              std::chrono::seconds(std::min(++it->attempts, 5));
                    ++it;
                }
            }
            usleep(100000);
        }
        shutdown();
        return 0;
    }
};
} // namespace
int run_master(const Config &config, int root_lock) {
    stopping = 0;
    struct sigaction action{};
    action.sa_handler = stop_master;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, nullptr);
    sigaction(SIGINT, &action, nullptr);
    Master master(config, root_lock);
    return master.run();
}
} // namespace xs
