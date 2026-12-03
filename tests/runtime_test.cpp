#include "runtime.hpp"
#include "fields.hpp"
#include "facets.hpp"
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
struct CancelAfterThree final : Xapian::MatchSpy {
    xs::FacetCollector facets;
    std::shared_ptr<xs::QueryBudget> budget;
    unsigned calls = 0;
    CancelAfterThree(const xs::FieldPlan &plan, std::shared_ptr<xs::QueryBudget> state)
        : facets(xs::json{{"fields", {"tag"}}, {"exact", true}}, plan), budget(std::move(state)) {}
    void operator()(const Xapian::Document &document, double weight) override {
        facets(document, weight);
        if (++calls == 3)
            budget->cancelled.store(true);
    }
};
} // namespace
int main() {
    std::string temporary = "/tmp/xs2-runtime-XXXXXX";
    if (!mkdtemp(temporary.data()))
        return 1;
    try {
        xs::Config config;
        config.root = temporary;
        config.runtime = std::make_shared<xs::Runtime>();
        config.worker_watch = 3;
        auto budget = std::make_shared<xs::QueryBudget>(60000);
        {
            xs::QueryExecution execution(config, 7, budget);
            xs::query_checkpoint();
            check(
                config.runtime->worker_overdue(3, budget->deadline + config.query_cancel_grace_ms),
                "Running query deadline was not published");
            budget->cancelled.store(true);
            try {
                xs::query_checkpoint();
                throw std::runtime_error("Cancellation was ignored");
            } catch (const xs::Error &error) {
                check(error.status == 504, "Wrong cancellation response");
            }
        }
        check(!config.runtime->worker_overdue(3, UINT64_MAX), "Completed query retained its watch");
        xs::query_checkpoint(); // task-local cancellation cannot affect the next request
        config.runtime->watch_query(4, 7, 1);
        config.runtime->reset_worker(3);
        check(config.runtime->worker_overdue(4, 1), "Replacement reset another worker's watch");
        const auto watcher = fork();
        if (watcher == 0) {
            config.runtime->retire_worker(4, 1);
            _exit(0);
        }
        int watcher_status;
        check(watcher > 0 && waitpid(watcher, &watcher_status, 0) == watcher,
              "Worker watch child failed");
        check(config.runtime->retirement(4) == 1, "Retirement request was not process-shared");
        config.runtime->reset_worker(4);
        check(config.runtime->retirement(4) == 0 && !config.runtime->worker_overdue(4, UINT64_MAX),
              "Reused watch retained old state");
        // Cancellation from inside a real native match callback must unwind the
        // matcher, clear the watch and leave the database usable by the next query.
        auto facet_plan = xs::field_plan(xs::json{
            {"format", 2},
            {"fields", xs::make_fields(xs::json::array({{{"name", "id"}, {"type", "id"}},
                                                        {{"name", "tag"}, {"sortable", true}}}))}});
        Xapian::WritableDatabase native("", Xapian::DB_BACKEND_INMEMORY);
        for (unsigned i = 0; i < 10; ++i) {
            Xapian::Document document;
            document.add_term("needle");
            document.add_value(facet_plan->at("tag").vno, "\x01value");
            native.add_document(document);
        }
        native.commit();
        auto interrupted = std::make_shared<xs::QueryBudget>(60000);
        CancelAfterThree spy(*facet_plan, interrupted);
        try {
            xs::QueryExecution execution(config, 7, interrupted);
            Xapian::Enquire matcher(native);
            matcher.set_query(Xapian::Query("needle"));
            matcher.add_matchspy(&spy);
            matcher.get_mset(0, 0, 10);
            throw std::runtime_error("Native callback cancellation was ignored");
        } catch (const xs::Error &error) {
            check(error.status == 504 && spy.calls == 3, "Native cancellation failed");
        }
        check(!config.runtime->worker_overdue(3, UINT64_MAX), "Native unwind retained its watch");
        xs::query_checkpoint();
        Xapian::Enquire recovered(native);
        recovered.set_query(Xapian::Query("needle"));
        check(recovered.get_mset(0, 1, 10).get_matches_lower_bound() == 10,
              "Native matcher was not reusable after cancellation");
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
