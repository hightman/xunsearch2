#include "scws_context.hpp"
#include <stdexcept>

namespace xs {
ScwsSource::ScwsSource(const char *dictionary, bool memory) {
    owner_.load_scws2(dictionary, memory);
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
template <class Consumer> void configure(Consumer &consumer) {
    auto context = default_source().clone();
    consumer.set_scws2(context.get());
    context.release(); // Xapian now owns the context, not a borrowed template pointer.
}
} // namespace
void initialize_scws2() {
    auto probe = default_source().clone();
}
void configure_scws2(Xapian::QueryParser &parser) {
    configure(parser);
}
void configure_scws2(Xapian::TermGenerator &generator) {
    configure(generator);
}
} // namespace xs
