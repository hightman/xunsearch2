#include "scws_context.hpp"
#include <atomic>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
#include <set>
#include <stdexcept>
#include <fstream>
#include <unistd.h>

namespace {
const std::string word = "克隆共享测试";
void check(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
void segment(scws2_t context) {
    std::unique_ptr<std::remove_pointer_t<scws2_result_t>, decltype(&scws2_result_free)> result(
        scws2_segment(context, word.data(), word.size(), SCWS2_STANDARD), scws2_result_free);
    check(result && scws2_result_count(result.get()) == 1, "Clone lost its dictionary");
    const auto *token = scws2_result_next(result.get());
    check(token && token->offset == 0 && token->length == word.size(), "Unexpected primary token");
}
void sharing(const std::filesystem::path &fixture, bool memory) {
    auto path = fixture.parent_path() / (memory ? "memory.xdb" : "mapped.xdb");
    std::filesystem::copy_file(fixture, path);
    auto source = std::make_unique<xs::ScwsSource>(path.c_str(), memory);
    // Once loaded, cloning must never reopen the file, including in memory mode.
    std::filesystem::remove(path);
    std::atomic<bool> failed{false};
    std::vector<std::thread> workers;
    for (int i = 0; i < 8; ++i)
        workers.emplace_back([&] {
            try {
                for (int j = 0; j < 100; ++j) {
                    auto context = source->clone();
                    segment(context.get());
                }
            } catch (...) {
                failed = true;
            }
        });
    for (auto &worker : workers)
        worker.join();
    check(!failed, "Concurrent clone/segmentation failed");
    std::vector<xs::ScwsHandle> survivors;
    std::set<scws2_t> addresses;
    for (int i = 0; i < 8; ++i) {
        auto context = source->clone();
        check(addresses.insert(context.get()).second, "Contexts must be independent");
        survivors.push_back(std::move(context));
    }
    source.reset();
    for (const auto &context : survivors)
        segment(context.get());
    check(scws2_set_options(survivors[0].get(), SCWS2_KEEP_SYMBOLS) == SCWS2_OK,
          "Cannot change clone options");
    const auto text = word + "!";
    for (int i = 0; i < 2; ++i) {
        auto result = scws2_segment(survivors[i].get(), text.data(), text.size(), SCWS2_STANDARD);
        check(result, "Cannot segment using surviving clone");
        auto count = scws2_result_count(result);
        scws2_result_free(result);
        check(count == (i == 0 ? 2u : 1u), "Clone options leaked into another context");
    }
}
void overlay_cache() {
    char filename[] = "/tmp/xs2-overlay-XXXXXX";
    const int fd = mkstemp(filename);
    check(fd >= 0, "Cannot create overlay fixture");
    close(fd);
    struct Cleanup {
        std::string path;
        ~Cleanup() { std::filesystem::remove(path); }
    } cleanup{filename};
    {
        std::ofstream text(filename);
        text << word << " 1000000 nz\n";
    }
    xs::validate_dictionary(filename);
    auto survivor = xs::project_scws2(filename);
    segment(survivor.get());
    std::atomic<bool> passed{true};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&] {
            try {
                for (int i = 0; i < 100; ++i) {
                    auto clone = xs::project_scws2(filename);
                    segment(clone.get());
                }
            } catch (...) {
                passed = false;
            }
        });
    for (auto &thread : threads)
        thread.join();
    check(passed, "Concurrent project template clones failed");
    for (int i = 0; i < 10; ++i) {
        const auto path = std::string(filename) + "-" + std::to_string(i);
        std::filesystem::copy_file(filename, path);
        auto clone = xs::project_scws2(path);
        std::filesystem::remove(path);
        segment(clone.get());
    }
    auto last = xs::project_scws2(filename);
    std::filesystem::remove(filename);
    check(xs::cached_scws2_sources() > 0, "Expected a live template cache");
    xs::prune_scws2_sources();
    check(xs::cached_scws2_sources() == 0, "Removed snapshots retained templates");
    segment(survivor.get());
    segment(last.get());
    bool missing = false;
    try {
        auto stale = xs::project_scws2(filename);
    } catch (const std::exception &) {
        missing = true;
    }
    check(missing, "A new request reused a removed snapshot");
}
} // namespace
int main(int argc, char **argv) {
    try {
        check(argc == 2, "Expected fixture path");
        sharing(argv[1], false);
        sharing(argv[1], true);
        xs::initialize_scws2();
        overlay_cache();
        Xapian::QueryParser first, second;
        Xapian::TermGenerator indexer;
        xs::configure_scws2(first);
        xs::configure_scws2(second);
        xs::configure_scws2(indexer);
        check(first.get_scws2() != second.get_scws2() && first.get_scws2() != indexer.get_scws2(),
              "Xapian consumers share a mutable context");
        auto a = first.parse_query("南京市长江大桥");
        auto b = second.parse_query("南京市长江大桥");
        check(a.get_description() == b.get_description(), "Cloned query contexts disagree");
        std::cout << "mmap/memory dictionary sharing, clone lifecycle, 8-thread cloning and Xapian "
                     "ownership: OK\n";
        return 0;
    } catch (const Xapian::Error &e) {
        std::cerr << e.get_description() << '\n';
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
    }
    return 1;
}
