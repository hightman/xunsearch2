#include "runtime.hpp"
#include "fields.hpp"
#include <sys/wait.h>
#include <sys/file.h>
#include <unistd.h>
#include <iostream>
namespace {
void check(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
template <typename F> void changed(F call) {
    try {
        call();
    } catch (const xs::Error &error) {
        check(error.status == 409, "Expected project_changed conflict");
        return;
    }
    throw std::runtime_error("Stale operation was accepted");
}
} // namespace
int main() {
    std::string temporary = "/tmp/xs2-runtime-XXXXXX";
    if (!mkdtemp(temporary.data()))
        return 1;
    try {
        xs::Config config;
        config.root = temporary;
        config.runtime = std::make_shared<xs::Runtime>();
        const auto path = xs::project_directory(config.root, "demo");
        xs::fs::create_directories(path);
        xs::Store store(path, true);
        auto schema = xs::json{
            {"format", 2},
            {"revision", 1},
            {"fields", xs::make_fields(xs::json::array({{{"name", "id"}, {"type", "id"}}}))}};
        store.begin();
        auto insert = store.sql("INSERT INTO projects(name,schema) VALUES('demo',?)");
        insert.bind(1, schema.dump()).step();
        const auto initial = xs::change_barrier(config, store);
        store.commit();
        config.runtime->publish(initial);
        xs::ProjectDirectory directory(path);
        directory.touch("publish.lock");
        xs::Request request;
        request.ingress_session = config.runtime->session;
        request.ingress_epoch = initial;
        xs::check_admission(config, request, store);
        std::shared_ptr<xs::ReplyScope> scope;
        {
            xs::ProjectGate gate(directory, false);
            scope = xs::reply_scope(config, "demo", directory, store);
        }
        {
            xs::ProjectGate exclusive(directory, true, false);
            check(exclusive.locked(), "Result scope retained its snapshot read lock");
        }
        // A forked coordinator changes the same anonymous shared clock. Advancing
        // before a failed transaction must not accidentally admit old input.
        const auto child = fork();
        if (child < 0)
            throw std::runtime_error("fork failed");
        if (child == 0) {
            config.runtime->advance();
            _exit(0);
        }
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "Shared-clock child failed");
        check(config.runtime->changed() > initial, "Clock was not process-shared");
        check(config.runtime->committed() == initial, "Uncommitted change admitted new input");
        auto unchanged = xs::refresh_scope(config, *scope);
        check(unchanged->revision == 1 && unchanged->observed == config.runtime->changed(),
              "Unrelated or rolled-back changes invalidated a good result");
        {
            xs::ProjectGate exclusive(directory, true);
            store.begin();
            const auto ticket = xs::change_barrier(config, store);
            check(config.runtime->committed() == initial, "Admission changed before commit");
            schema["revision"] = 2;
            auto update = store.sql("UPDATE projects SET schema=? WHERE name='demo'");
            update.bind(1, schema.dump()).step();
            store.commit();
            config.runtime->publish(ticket);
        }
        changed([&] { xs::check_admission(config, request, store); });
        changed([&] { xs::refresh_scope(config, *scope); });
        request.ingress_epoch = config.runtime->committed();
        xs::check_admission(config, request, store);
        // A new master has a new session; persisted counters from another
        // master are not compared, while requests from old workers are rejected.
        auto previous = config.runtime;
        config.runtime = std::make_shared<xs::Runtime>();
        changed([&] { xs::check_admission(config, request, store); });
        request.ingress_session = config.runtime->session;
        request.ingress_epoch = config.runtime->committed();
        xs::check_admission(config, request, store);
        scope.reset();
        unchanged.reset();
        xs::fs::remove_all(temporary);
        std::cout << "Runtime admission and result publication checks passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        xs::fs::remove_all(temporary);
        return 1;
    }
}
