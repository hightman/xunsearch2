#pragma once
#include "storage.hpp"
#include <atomic>
#include <memory>
namespace xs {
// Anonymous shared memory exists only for this master's process family. Project
// barriers themselves live in project metadata and remain independent units.
class Runtime {
    struct Clock {
        std::atomic<std::uint64_t> changed{1}, committed{1};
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
};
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
