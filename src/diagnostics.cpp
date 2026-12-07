#include "diagnostics.hpp"
#include "runtime.hpp"
#include "index_storage.hpp"
#include <xapian.h>
namespace xs {
namespace {
std::string safe_message(const std::string &message) {
    const auto clipped = message.substr(0, 2048);
    return json::parse(json(clipped).dump(-1, ' ', false, json::error_handler_t::replace))
        .get<std::string>();
}
std::string record_key(const std::string &name) {
    return "diagnostics.import." + name;
}
json read_record(Store &store, const std::string &name) {
    auto read = store.sql("SELECT value FROM metadata WHERE key=?");
    read.bind(1, record_key(name));
    if (read.step()) {
        const auto value = json::parse(read.text(0), nullptr, false);
        bool valid = value.is_object();
        for (const auto *key :
             {"batches", "operations", "document_operations", "bytes", "failures"})
            valid = valid && value.contains(key) && value[key].is_number_unsigned();
        for (const auto *key : {"last_batch", "last_failure"})
            valid =
                valid && value.contains(key) && (value[key].is_null() || value[key].is_object());
        valid = valid && value.contains("since_ms") &&
                (value["since_ms"].is_null() || value["since_ms"].is_number_unsigned());
        if (valid)
            return value;
    }
    return {
        {"since_ms", nullptr}, {"batches", 0},  {"operations", 0},       {"document_operations", 0},
        {"bytes", 0},          {"failures", 0}, {"last_batch", nullptr}, {"last_failure", nullptr}};
}
void write_record(Store &store, const std::string &name, json record) {
    if (record["since_ms"].is_null())
        record["since_ms"] = wall_time_ms();
    auto write = store.sql("INSERT INTO metadata(key,value) VALUES(?,?) ON CONFLICT(key) DO UPDATE "
                           "SET value=excluded.value");
    write.bind(1, record_key(name)).bind(2, record.dump()).step();
}
json error_info(const std::string &kind, const std::string &message) {
    return {{"kind", kind}, {"message", safe_message(message)}};
}
} // namespace
json processing_diagnostics(Store &store, const std::string &name) {
    return read_record(store, name);
}
void note_import_batch(Store &store, const std::string &project, const std::string &name,
                       std::int64_t sequence, double elapsed_ms) {
    // Count durable acknowledgements, not native replay attempts. This happens
    // in the same transaction as queue reclamation and progress acknowledgement.
    auto count =
        store.sql("SELECT count(*),coalesce(sum(documents),0),coalesce(sum(bytes),0) FROM queue "
                  "WHERE project=? AND db=? AND id<=? AND kind NOT IN ('publish','cancel')");
    count.bind(1, project).bind(2, name).bind(3, sequence);
    count.step();
    if (!count.number(0))
        return;
    auto record = read_record(store, name);
    record["batches"] = record["batches"].get<std::uint64_t>() + 1;
    record["operations"] = record["operations"].get<std::uint64_t>() + count.number(0);
    record["document_operations"] =
        record["document_operations"].get<std::uint64_t>() + count.number(1);
    record["bytes"] = record["bytes"].get<std::uint64_t>() + count.number(2);
    record["last_batch"] = {
        {"at_ms", wall_time_ms()},       {"sequence", sequence},
        {"operations", count.number(0)}, {"document_operations", count.number(1)},
        {"bytes", count.number(2)},      {"elapsed_ms", elapsed_ms}};
    write_record(store, name, std::move(record));
}
void note_import_failure(Store &store, const std::string &name, const json &message) {
    auto record = read_record(store, name);
    record["failures"] = record["failures"].get<std::uint64_t>() + 1;
    auto failure = error_info(message.value("failure_type", std::string("importer_error")),
                              message.value("error", std::string("Unknown importer failure")));
    failure["at_ms"] = wall_time_ms();
    record["last_failure"] = std::move(failure);
    write_record(store, name, std::move(record));
}
json project_diagnostics(const Config &config, const std::string &project,
                         ProjectDirectory &directory, Store &store) {
    const auto state = store.primary(project);
    json index = {{"available", false}, {"sampled_at_ms", wall_time_ms()}};
    try {
        if (pending_write(project_directory(config.root, project), state))
            throw Error(503, "index_recovery_pending",
                        "A committed index change is awaiting recovery");
        std::uint64_t documents = 0, bytes = 0;
        unsigned components = 0;
        bool complete = true;
        for (const auto &component : online_components(state)) {
            query_checkpoint();
            const auto path = locate_index(project_directory(config.root, project), component);
            Xapian::Database db(path.string());
            documents += db.get_doccount();
            ++components;
            unsigned entries = 0;
            for (const auto &entry : fs::directory_iterator(path)) {
                query_checkpoint();
                if (++entries > 128) {
                    complete = false;
                    break;
                }
                if (fs::is_regular_file(entry.symlink_status()))
                    bytes += entry.file_size();
            }
        }
        index.update({{"available", true},
                      {"documents", documents},
                      {"bytes", bytes},
                      {"bytes_complete", complete},
                      {"components", components}});
    } catch (const Error &error) {
        if (error.status == 504)
            throw;
        index["error"] = error_info(error.code, error.what());
    } catch (const Xapian::Error &error) {
        index["error"] = error_info(error.get_type(), error.get_description());
    } catch (const std::exception &error) {
        index["error"] = error_info("index_unavailable", error.what());
    }
    std::error_code code;
    const auto space = fs::space(project_directory(config.root, project), code);
    json disk = {{"available", !code}};
    if (!code)
        disk.update({{"capacity_bytes", space.capacity},
                     {"free_bytes", space.free},
                     {"available_bytes", space.available}});
    else
        disk["error"] = error_info("filesystem_unavailable", code.message());
    if (!directory.current())
        throw Error(404, "project_not_found", "Project was removed or replaced");
    return {{"status", store.project_status(project, config)},
            {"index", index},
            {"filesystem", disk},
            {"processing",
             {{"index", processing_diagnostics(store, state["name"].get<std::string>())},
              {"search_log", processing_diagnostics(store, "log")}}},
            {"active_importers",
             config.runtime ? config.runtime->importer_activity(store.identity()) : json(nullptr)}};
}
} // namespace xs
