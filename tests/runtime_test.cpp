#include "runtime.hpp"
#include "fields.hpp"
#include "index_storage.hpp"
#include "facets.hpp"
#include <sys/wait.h>
#include <sys/file.h>
#include <unistd.h>
#include <iostream>
#include <future>
#include <numeric>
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
void test_reader_reuse(const xs::fs::path &path) {
    const xs::IndexComponent shard{std::string(32, 'd'), "view", 1};
    const auto dir = path / shard.canonical;
    xs::create_index(dir, shard.id, 1, 0);
    {
        xs::IndexReader first(path, shard);
        check(!first.database().get_doccount(), "New shard contains documents");
    }
    check(xs::has_idle_index_readers(), "Read handle not returned");
    {
        Xapian::WritableDatabase writer(dir.string(), Xapian::DB_OPEN);
        writer.add_document(Xapian::Document());
        writer.commit();
    }
    {
        xs::IndexReader refreshed(path, shard);
        check(!xs::has_idle_index_readers(), "Active handle still available to another reader");
        check(refreshed.database().get_doccount() == 1, "Reused handle returned an old revision");
        xs::IndexReader concurrent(path, shard);
        check(&concurrent.database() != &refreshed.database(), "Readers shared a live handle");
    }
    // A restored tree may have the original component ID but different files.
    xs::fs::rename(dir, path / "original");
    xs::create_index(dir, shard.id, 1, 0);
    {
        xs::IndexReader restored(path, shard);
        check(!restored.database().get_doccount(), "Replaced directory reused an old handle");
    }
    xs::fs::rename(dir, path / xs::retired_path(shard.id));
    xs::create_index(dir, std::string(32, 'e'), 2, 0);
    {
        xs::IndexReader retired(path, shard);
        check(retired.database().get_metadata("xs.index_id") == shard.id,
              "Reader switched generations during publication");
    }
    xs::fs::remove_all(path / xs::retired_path(shard.id));
    try {
        xs::IndexReader missing(path, shard);
        throw std::runtime_error("Missing shard served from a cached handle");
    } catch (const xs::Error &error) {
        check(error.code == "project_index_unavailable", "Wrong missing shard error");
    }
}
void test_publication_sync_retry(const xs::ProjectDirectory &directory, const xs::fs::path &path) {
    if (geteuid() == 0)
        return; // Root can open the directory despite the restricted mode.
    const std::string id(32, 'c');
    xs::create_index(path / "prepared", id, 1, 0);
    xs::json plan = {{"moves", {{{"id", id}, {"from", "prepared"}, {"to", "published"}}}}};
    auto publish = [&] { xs::move_publication(directory, path, plan, [] { return true; }); };
    // Permit rename and lookup, but not opening the parent for fsync. Both
    // the original move and a replay of the already moved component must fail.
    const auto mode = xs::fs::status(path).permissions();
    xs::fs::permissions(path, xs::fs::perms::owner_write | xs::fs::perms::owner_exec);
    unsigned failures = 0;
    try {
        for (int i = 0; i < 2; ++i) {
            try {
                publish();
            } catch (const std::runtime_error &e) {
                if (std::string(e.what()) != "Cannot open index parent directory")
                    throw;
                ++failures;
            }
        }
    } catch (...) {
        xs::fs::permissions(path, mode);
        throw;
    }
    xs::fs::permissions(path, mode);
    check(failures == 2 && xs::index_identity(path / "published") == id,
          "Replayed directory move skipped the durability barrier");
    publish();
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
        // Hold one running task and one queued task: snapshots must distinguish
        // both, reject overload, then count every completion exactly once.
        xs::Pool pool(1, 1);
        std::promise<void> entered, release;
        auto released = release.get_future().share();
        check(pool.submit(
                  [&] {
                      entered.set_value();
                      released.wait();
                  },
                  10),
              "First task rejected");
        entered.get_future().wait();
        check(pool.submit([] {}, 20), "Waiting task rejected");
        check(!pool.submit([] {}, 30), "Overload accepted");
        auto busy = pool.snapshot();
        check(busy.running == 1 && busy.queued == 1 && busy.bytes == 20 && busy.rejected == 1,
              "Running and waiting gauges disagree");
        release.set_value();
        pool.join();
        const auto drained = pool.snapshot();
        check(drained.completed == 2 && drained.accepted == 2 && drained.running == 0 &&
                  drained.bytes == 0 && drained.wait.count == 2 && drained.execution.count == 2 &&
                  std::accumulate(drained.execution.buckets.begin(),
                                  drained.execution.buckets.end(), std::uint64_t{0}) == 2,
              "Completion timing lost or double-counted a task");
        const std::string identity(32, 'a'), other(32, 'b');
        const auto sampler = fork();
        if (sampler == 0) {
            config.runtime->count(xs::Runtime::http_received, 7);
            config.runtime->response(504);
            config.runtime->sample_worker(3, 0, 1, 20, 2, drained, drained);
            config.runtime->sample_importers(
                {{123, xs::monotonic_ms(), 0, identity}, {456, xs::monotonic_ms(), 1, other}});
            _exit(0);
        }
        int sampler_status;
        check(sampler > 0 && waitpid(sampler, &sampler_status, 0) == sampler &&
                  WIFEXITED(sampler_status) && WEXITSTATUS(sampler_status) == 0,
              "Diagnostic child failed");
        auto diagnostic = config.runtime->diagnostics(config);
        check(diagnostic["http"]["received"] == 7 && diagnostic["http"]["timeouts"] == 1 &&
                  diagnostic["workers"][0]["pid"] == sampler,
              "Diagnostic sampling was not process-shared");
        auto active = config.runtime->importer_activity(identity);
        check(active["available"] == true && active["items"].size() == 1 &&
                  active["items"][0]["pid"] == 123,
              "Project importer samples leaked another project");
        config.runtime->reset_worker(3);
        diagnostic = config.runtime->diagnostics(config);
        check(diagnostic["workers"].empty() && diagnostic["http"]["received"] == 7,
              "Worker replacement cleared master counters or retained dead gauges");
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
        config.runtime->retire_worker(4, 2);
        config.runtime->retire_worker(4, 1);
        check(config.runtime->retirement(4) == 2, "Late signal revoked drain authorization");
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
        test_publication_sync_retry(directory, path);
        test_reader_reuse(path);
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
