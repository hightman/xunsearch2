#include "index_storage.hpp"
#include "candidates.hpp"
#include "authorization.hpp"
#include <fcntl.h>
#include <unistd.h>
#include <set>
#include <fstream>
#include <cerrno>
#include <atomic>
#include <chrono>
#include <mutex>
#include <sys/stat.h>
namespace xs {
namespace {
void valid_index_id(const std::string &id) {
    require(
        id.size() == 32 &&
            std::all_of(id.begin(), id.end(),
                        [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }),
        "Invalid physical index identity");
}
void retire(json &plan, const std::string &id, int generation, const std::string &dictionary = "") {
    for (auto &entry : plan["retired"])
        if (entry["id"] == id) {
            if (!dictionary.empty())
                entry["dictionary"] = dictionary;
            return;
        }
    plan["retired"].push_back({{"id", id}, {"generation", generation}, {"dictionary", dictionary}});
}
void movement(json &plan, const std::string &id, const fs::path &from, const fs::path &to) {
    plan["moves"].push_back({{"id", id}, {"from", from.string()}, {"to", to.string()}});
}
json base_publication(Store &store, const std::string &kind, int generation,
                      const std::string &delta_id, std::int64_t sequence) {
    valid_index_id(delta_id);
    return {{"id", store.new_id()},  {"kind", kind},         {"generation", generation},
            {"delta", delta_id},     {"sequence", sequence}, {"retired", json::array()},
            {"moves", json::array()}};
}
} // namespace
json initial_layout(Store &store) {
    return {{"delta", store.new_id()}, {"dictionary", ""}, {"retired", json::array()}};
}
void save_layout(Store &store, const std::string &project, const std::string &name,
                 const json &layout) {
    auto update = store.sql("UPDATE databases SET layout=? WHERE project=? AND name=?");
    update.bind(1, layout.dump()).bind(2, project).bind(3, name).step();
}
std::vector<IndexComponent> online_components(const json &state) {
    const auto &layout = state.at("layout");
    const auto name = state.at("name").get<std::string>();
    valid_name(name);
    const auto generation = state.at("active_generation").get<int>();
    std::vector<IndexComponent> result{{str(layout, "delta"), name, generation}};
    if (layout.contains("archive"))
        result.push_back({str(layout, "archive"), name + "_a", generation});
    return result;
}
fs::path retired_path(const std::string &id) {
    valid_index_id(id);
    return ".retired-" + id;
}
fs::path prepared_path(const std::string &id) {
    valid_index_id(id);
    return ".prepared-" + id;
}
std::string index_identity(const fs::path &path) {
    if (!fs::is_directory(path) || !fs::exists(path / "iamglass"))
        return {};
    return Xapian::Database(path.string()).get_metadata("xs.index_id");
}
fs::path locate_index(const fs::path &directory, const IndexComponent &component) {
    valid_index_id(component.id);
    for (const auto &name : {fs::path(component.canonical), retired_path(component.id)}) {
        const auto path = directory / name;
        try {
            if (index_identity(path) == component.id)
                return path;
        } catch (const Xapian::Error &) {
        }
    }
    throw Error(503, "project_index_unavailable", "An expected index component is unavailable");
}
struct ReaderHandle {
    fs::path path;
    std::string id;
    dev_t device;
    ino_t inode;
    Xapian::Database db;
    std::chrono::steady_clock::time_point idle_since;

    ReaderHandle(const fs::path &path, const std::string &id, const struct stat &info)
        : path(path), id(id), device(info.st_dev), inode(info.st_ino), db(path.string()) {}
};

namespace {
// Xapian copies share a backend. Only idle handles are pooled, never a live
// request's shards or the combined database built from them.
struct ReaderPool {
    static constexpr unsigned limit = 16;
    std::mutex mutex;
    std::vector<std::unique_ptr<ReaderHandle>> idle;
    std::atomic<unsigned> count{0};

    ReaderPool() { idle.reserve(limit); }

    std::unique_ptr<ReaderHandle> take(const fs::path &path, const std::string &id,
                                       const struct stat &info) {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = idle.rbegin(); it != idle.rend(); ++it) {
            const auto &entry = **it;
            if (entry.path == path && entry.id == id && entry.device == info.st_dev &&
                entry.inode == info.st_ino) {
                auto handle = std::move(*it);
                idle.erase(std::next(it).base());
                count = idle.size();
                return handle;
            }
        }
        return {};
    }

    void put(std::unique_ptr<ReaderHandle> handle) {
        std::unique_ptr<ReaderHandle> evicted;
        std::lock_guard<std::mutex> lock(mutex);
        if (idle.size() == limit) {
            evicted = std::move(idle.front());
            idle.erase(idle.begin());
        }
        handle->idle_since = std::chrono::steady_clock::now();
        idle.push_back(std::move(handle));
        count = idle.size();
    }
};
ReaderPool &reader_pool() {
    static ReaderPool pool;
    return pool;
}
} // namespace

bool has_idle_index_readers() {
    return reader_pool().count != 0;
}
void prune_index_readers() {
    auto &pool = reader_pool();
    const auto cutoff = std::chrono::steady_clock::now() - std::chrono::seconds(5);
    std::vector<std::unique_ptr<ReaderHandle>> expired;
    std::lock_guard<std::mutex> lock(pool.mutex);
    while (!pool.idle.empty() && pool.idle.front()->idle_since <= cutoff) {
        expired.push_back(std::move(pool.idle.front()));
        pool.idle.erase(pool.idle.begin());
    }
    pool.count = pool.idle.size();
}

IndexReader::IndexReader(const fs::path &directory, const IndexComponent &component) {
    valid_index_id(component.id);
    for (const auto &name : {fs::path(component.canonical), retired_path(component.id)}) {
        const auto path = directory / name;
        struct stat info{};
        if (lstat(path.c_str(), &info) || !S_ISDIR(info.st_mode) ||
            !fs::is_regular_file(path / "iamglass"))
            continue;
        auto cached = reader_pool().take(path, component.id, info);
        if (cached) {
            try {
                cached->db.reopen();
                if (cached->db.get_metadata("xs.index_id") == component.id) {
                    handle_ = std::move(cached);
                    return;
                }
            } catch (const Xapian::DatabaseError &) {
                // A failed reopen invalidates the handle. Try a fresh open below.
            }
            cached.reset();
        }
        try {
            auto fresh = std::make_unique<ReaderHandle>(path, component.id, info);
            if (fresh->db.get_metadata("xs.index_id") == component.id) {
                handle_ = std::move(fresh);
                return;
            }
        } catch (const Xapian::Error &) {
            // Publication may already have moved this shard to its retired path.
        }
    }
    throw Error(503, "project_index_unavailable", "An expected index component is unavailable");
}
IndexReader::IndexReader(IndexReader &&) noexcept = default;
IndexReader::~IndexReader() {
    if (handle_ && !std::uncaught_exceptions())
        reader_pool().put(std::move(handle_));
}
Xapian::Database &IndexReader::database() const {
    return handle_->db;
}
void sync_index_directory(const fs::path &directory) {
    int fd = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        throw std::runtime_error("Cannot open index parent directory");
    const auto result = fsync(fd);
    close(fd);
    if (result < 0)
        throw std::runtime_error("Cannot sync index parent directory");
}
void create_index(const fs::path &path, const std::string &id, int generation,
                  std::int64_t sequence) {
    valid_index_id(id);
    fs::create_directory(path);
    {
        Xapian::WritableDatabase db(path.string(), Xapian::DB_CREATE_OR_OPEN);
        const auto existing = db.get_metadata("xs.index_id");
        if (!existing.empty()) {
            require(existing == id, "Index path belongs to a different physical index");
            return;
        }
        require(db.get_doccount() == 0 && db.synonym_keys_begin() == db.synonym_keys_end(),
                "Cannot initialize a non-empty unmanaged index");
        db.set_metadata("xs.index_id", id);
        db.set_metadata("xs.generation", std::to_string(generation));
        db.set_metadata("xs.applied", std::to_string(sequence));
        db.commit();
    }
    sync_index_directory(path.parent_path().empty() ? fs::path(".") : path.parent_path());
}
void write_journal(const fs::path &path, const json &journal) {
    const auto temporary = fs::path(path.string() + ".tmp");
    int fd = open(temporary.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        throw std::runtime_error("Cannot create index write journal");
    try {
        const auto data = journal.dump();
        std::size_t offset = 0;
        while (offset < data.size()) {
            const auto written = write(fd, data.data() + offset, data.size() - offset);
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0)
                throw std::runtime_error("Cannot write index journal");
            offset += static_cast<std::size_t>(written);
        }
        if (fsync(fd) < 0)
            throw std::runtime_error("Cannot sync index journal");
        close(fd);
        fd = -1;
        fs::rename(temporary, path);
        sync_index_directory(path.parent_path().empty() ? fs::path(".") : path.parent_path());
    } catch (...) {
        if (fd >= 0)
            close(fd);
        throw;
    }
}
void clear_journal(const fs::path &path) {
    if (fs::remove(path))
        sync_index_directory(path.parent_path().empty() ? fs::path(".") : path.parent_path());
}
bool pending_write(const fs::path &directory, const json &state) {
    const auto path = directory / (state["name"].get<std::string>() + ".pending");
    if (!fs::exists(path))
        return false;
    try {
        std::ifstream input(path);
        const auto journal = json::parse(input);
        return journal["delta"] == state["layout"]["delta"];
    } catch (const std::exception &) {
        return true;
    }
}
void replace_synonyms(Xapian::WritableDatabase &target, const std::vector<fs::path> &sources) {
    Xapian::Database source;
    for (const auto &path : sources)
        source.add_database(Xapian::Database(path.string()));
    std::vector<std::string> keys;
    for (auto key = target.synonym_keys_begin(); key != target.synonym_keys_end(); ++key)
        keys.push_back(*key);
    for (const auto &key : keys)
        target.clear_synonyms(key);
    for (auto key = source.synonym_keys_begin(); key != source.synonym_keys_end(); ++key)
        for (auto term = source.synonyms_begin(*key); term != source.synonyms_end(*key); ++term)
            target.add_synonym(*key, *term);
}
json rebuild_publication(Store &store, const json &state, const std::string &delta_id,
                         std::int64_t sequence) {
    require(state["mode"] == "finishing", "Project is not finishing a rebuild");
    const auto &layout = state.at("layout");
    const auto &rebuild = layout.at("rebuild");
    const auto name = state.at("name").get<std::string>();
    auto plan =
        base_publication(store, "rebuild", rebuild["generation"].get<int>(), delta_id, sequence);
    plan["archive"] = rebuild["id"];
    plan["dictionary"] = rebuild.value("dictionary", std::string());
    for (const auto &component : online_components(state)) {
        movement(plan, component.id, component.canonical, retired_path(component.id));
        retire(plan, component.id, component.generation,
               state["layout"].value("dictionary", std::string()));
    }
    movement(plan, str(rebuild, "id"), name + "_re", name + "_a");
    movement(plan, delta_id, prepared_path(delta_id), name);
    return plan;
}
json archive_publication(Store &store, const json &state) {
    require(state["mode"] == "archiving", "Project is not archiving");
    const auto &job = state["layout"]["archive_job"];
    const auto name = str(state, "name");
    auto plan = base_publication(store, "archive", job["generation"].get<int>(), str(job, "delta"),
                                 job["sequence"].get<std::int64_t>());
    plan["archive"] = job["archive"];
    plan["dictionary"] = state["layout"].value("dictionary", std::string());
    for (const auto &component : online_components(state)) {
        movement(plan, component.id, component.canonical, retired_path(component.id));
        retire(plan, component.id, component.generation,
               state["layout"].value("dictionary", std::string()));
    }
    movement(plan, str(job, "archive"), prepared_path(str(job, "archive")), name + "_a");
    movement(plan, str(job, "delta"), prepared_path(str(job, "delta")), name);
    return plan;
}
json reset_publication(Store &store, const json &state, const std::string &delta_id,
                       const json &schema, const fs::path &directory) {
    const auto name = state.at("name").get<std::string>();
    auto plan = base_publication(store, "reset", state["next_generation"].get<int>(), delta_id,
                                 state["accepted"].get<std::int64_t>());
    plan["schema"] = schema;
    for (const auto &component : online_components(state))
        retire(plan, component.id, component.generation,
               state["layout"].value("dictionary", std::string()));
    const auto &layout = state["layout"];
    if (layout.contains("rebuild"))
        retire(plan, str(layout["rebuild"], "id"), layout["rebuild"]["generation"].get<int>(),
               layout["rebuild"].value("dictionary", std::string()));
    if (layout.contains("publication")) {
        const auto &old = layout["publication"];
        retire(plan, str(old, "delta"), old["generation"].get<int>(),
               old.value("dictionary", std::string()));
        if (old.contains("archive"))
            retire(plan, str(old, "archive"), old["generation"].get<int>(),
                   old.value("dictionary", std::string()));
        for (const auto &entry : old["retired"])
            retire(plan, str(entry, "id"), entry["generation"].get<int>(),
                   entry.value("dictionary", std::string()));
    }
    for (const auto &canonical : {name, name + "_a", name + "_re"}) {
        const auto path = directory / canonical;
        if (!fs::exists(path))
            continue;
        Xapian::Database db(path.string());
        const auto id = db.get_metadata("xs.index_id");
        valid_index_id(id);
        movement(plan, id, canonical, retired_path(id));
        retire(plan, id, std::stoi(db.get_metadata("xs.generation")));
    }
    movement(plan, delta_id, prepared_path(delta_id), name);
    return plan;
}
void move_publication(const ProjectDirectory &directory, const fs::path &path, const json &plan,
                      const std::function<bool()> &current) {
    for (const auto &move : plan.at("moves")) {
        if (!directory.current() || !current())
            throw std::runtime_error("Index publication became obsolete");
        const auto id = str(move, "id");
        const auto from = path / str(move, "from"), to = path / str(move, "to");
        if (index_identity(to) != id) {
            require(!fs::exists(to), "Index publication destination is occupied");
            require(index_identity(from) == id, "Index publication source is unavailable");
            fs::rename(from, to);
        }
        // A previous attempt may have renamed the directory but failed its fsync.
        // Replay the durability barrier before acknowledging the move in SQLite.
        sync_index_directory(path);
    }
}
json finish_publication(Store &store, const std::string &project, const std::string &name,
                        const std::string &publication_id) {
    auto state = store.database(project, name);
    auto layout = state["layout"];
    require(layout.contains("publication") && layout["publication"]["id"] == publication_id,
            "Index publication is obsolete");
    const auto plan = layout["publication"];
    for (const auto &entry : plan["retired"]) {
        bool present = false;
        for (const auto &old : layout["retired"])
            if (old["id"] == entry["id"])
                present = true;
        if (!present)
            layout["retired"].push_back(entry);
    }
    layout["delta"] = plan["delta"];
    layout["dictionary"] = plan.value("dictionary", std::string());
    layout.erase("archive");
    if (plan.contains("archive"))
        layout["archive"] = plan["archive"];
    layout.erase("rebuild");
    layout.erase("publication");
    layout.erase("archive_job");
    layout["delta_documents"] = 0;
    layout["delta_bytes"] = 0;
    if (plan["kind"] == "archive")
        layout["archive_count"] = layout.value("archive_count", std::int64_t(0)) + 1;
    std::int64_t discarded_operations = 0, discarded_documents = 0;
    if (plan["kind"] == "reset") {
        auto jobs = store.sql("SELECT kind,payload FROM queue WHERE project=? AND db=?");
        jobs.bind(1, project).bind(2, name);
        while (jobs.step()) {
            if (jobs.text(0) == "synonyms")
                continue;
            ++discarded_operations;
            if (jobs.text(0) == "upsert" || jobs.text(0) == "delete_ids")
                discarded_documents += json::parse(jobs.text(1)).size();
            else if (jobs.text(0) == "delete")
                ++discarded_documents;
        }
        auto clear = store.sql("DELETE FROM queue WHERE project=? AND db=?");
        clear.bind(1, project).bind(2, name).step();
        auto schema = store.sql("UPDATE projects SET schema=? WHERE name=?");
        schema.bind(1, plan["schema"].dump()).bind(2, project).step();
        if (plan.contains("authorization"))
            set_project_password(store, plan["authorization"]);
    } else {
        auto clear = store.sql("DELETE FROM queue WHERE project=? AND db=? AND id<=?");
        clear.bind(1, project).bind(2, name).bind(3, plan["sequence"].get<std::int64_t>()).step();
    }
    auto update =
        store.sql("UPDATE databases SET layout=?,active_generation=?,write_generation=?,"
                  "mode='normal',error='',applied=max(applied,?) WHERE project=? AND name=?");
    update.bind(1, layout.dump())
        .bind(2, plan["generation"].get<int>())
        .bind(3, plan["generation"].get<int>())
        .bind(4, plan["sequence"].get<std::int64_t>())
        .bind(5, project)
        .bind(6, name)
        .step();
    if (name == "db" && (plan["kind"] == "reset" || plan["kind"] == "rebuild"))
        reset_candidate_source(store);
    return {{"operations", discarded_operations}, {"documents", discarded_documents}};
}
} // namespace xs
