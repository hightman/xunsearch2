#include "storage.hpp"
#include <chrono>
#include <iostream>
#include <vector>

int main(int argc, char **argv) {
    try {
        if (argc != 2)
            throw std::runtime_error("Usage: storage_bench EMPTY_TEMP_DIRECTORY");
        xs::json results = xs::json::array();
        constexpr int records = 1024;
        const xs::json schema = {
            {"format", 2},
            {"revision", 1},
            {"fields", xs::make_fields(xs::json::array({{{"name", "id"}, {"type", "id"}},
                                                        {{"name", "body"}, {"type", "body"}}}))}};
        for (int group : {1, 16, 128}) {
            auto root = xs::fs::path(argv[1]) / std::to_string(group);
            if (xs::fs::exists(root))
                throw std::runtime_error("Benchmark directory already exists");
            xs::fs::create_directories(root);
            xs::Store store(root, true);
            store.begin();
            auto project = store.sql("INSERT INTO projects(name,schema) VALUES('bench',?)");
            project.bind(1, schema.dump()).step();
            store.exec("INSERT INTO databases(project,name,role) VALUES('bench','db','primary')");
            store.commit();
            const auto start = std::chrono::steady_clock::now();
            for (int first = 0; first < records; first += group) {
                store.begin();
                for (int i = first; i < std::min(first + group, records); ++i) {
                    const xs::json document = {
                        {"id", std::to_string(i)},
                        {"values", {{"0", std::to_string(i)}, {"1", std::string(1024, 'x')}}}};
                    store.enqueue("bench", "db", 1, "upsert", xs::json::array({document}),
                                  schema);
                }
                store.commit();
            }
            const auto elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            auto count = store.sql("SELECT count(*) FROM queue");
            count.step();
            if (count.number(0) != records ||
                store.database("bench", "db")["accepted"] != records)
                throw std::runtime_error("Queue validation failed");
            results.push_back({{"records_per_transaction", group},
                               {"records", records},
                               {"transactions", records / group},
                               {"seconds", elapsed},
                               {"records_per_second", records / elapsed}});
        }
        std::cout << xs::json(
                         {{"kind", "isolated_queue_transaction_microbenchmark"},
                          {"sqlite_runtime", sqlite3_libversion()},
                          {"document_bytes", 1024},
                          {"durability", "WAL + synchronous FULL + fullfsync"},
                          {"includes", "queue inserts, schema snapshots, usage triggers and "
                                       "accepted counter updates; one persistent connection"},
                          {"excludes", "HTTP, IPC, Xapian and concurrent readers; grouping is "
                                       "experimental, not implemented for separate HTTP requests"},
                          {"results", results}})
                         .dump(2)
                  << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
