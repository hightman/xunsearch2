#include "runtime.hpp"
#include <sys/mman.h>
#include <unistd.h>
#include <random>
#include <new>
namespace xs {
namespace {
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
}
Runtime::~Runtime() {
    munmap(clock_, sizeof(Clock));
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
