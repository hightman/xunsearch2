#include "scws_context.hpp"
#include <stdexcept>
#include <list>

namespace xs {
ScwsSource::ScwsSource(const char *dictionary, bool memory) {
    owner_.load_scws2(dictionary, memory);
}
ScwsSource::ScwsSource(ScwsHandle context, const std::string &overlay) {
    if (scws2_add_dict(context.get(), overlay.c_str(), SCWS2_DICT_TEXT) != SCWS2_OK)
        throw std::invalid_argument(scws2_strerror(context.get()));
    owner_.set_scws2(context.get());
    context.release();
}
ScwsHandle ScwsSource::clone() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto source = static_cast<scws2_t>(owner_.get_scws2());
    ScwsHandle result(scws2_clone(source));
    if (!result)
        throw std::runtime_error(std::string("Cannot clone scws2 context: ") +
                                 scws2_strerror(source));
    return result;
}
namespace {
ScwsSource &default_source() {
    // Initialized once, before HTTP worker creation. No mutable Xapian object is shared with
    // workers.
    static ScwsSource source;
    return source;
}
template <class Consumer> void configure(Consumer &consumer, const std::string &snapshot) {
    auto context = project_scws2(snapshot);
    consumer.set_scws2(context.get());
    context.release(); // Xapian now owns the context, not a borrowed template pointer.
}
} // namespace
void initialize_scws2() {
    auto probe = default_source().clone();
}
ScwsHandle project_scws2(const std::string &snapshot) {
    if (snapshot.empty())
        return default_source().clone();
    // Snapshot paths are immutable, UUID-named and project-scoped. Eviction only drops
    // the template; outstanding clones retain their reference-counted dictionaries.
    static std::mutex mutex;
    static std::list<std::pair<std::string, std::shared_ptr<ScwsSource>>> cache;
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto i = cache.begin(); i != cache.end(); ++i)
            if (i->first == snapshot) {
                auto source = i->second;
                cache.splice(cache.begin(), cache, i);
                return source->clone();
            }
    }
    auto source = std::make_shared<ScwsSource>(default_source().clone(), snapshot);
    {
        std::lock_guard<std::mutex> lock(mutex);
        cache.emplace_front(snapshot, source);
        if (cache.size() > 8)
            cache.pop_back();
    }
    return source->clone();
}
void validate_dictionary(const std::string &path) {
    ScwsHandle context(scws2_new());
    if (!context)
        throw std::bad_alloc();
    if (scws2_set_dict(context.get(), path.c_str(), SCWS2_DICT_TEXT) != SCWS2_OK)
        throw std::invalid_argument(scws2_strerror(context.get()));
}
void configure_scws2(Xapian::QueryParser &parser, const std::string &snapshot) {
    configure(parser, snapshot);
}
void configure_scws2(Xapian::TermGenerator &generator, const std::string &snapshot) {
    configure(generator, snapshot);
}
} // namespace xs
