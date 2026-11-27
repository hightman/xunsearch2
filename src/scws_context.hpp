#pragma once
#include <scws2.h>
#include <xapian.h>
#include <memory>
#include <mutex>
#include <type_traits>

namespace xs {
struct ScwsDeleter {
    void operator()(scws2_t context) const noexcept { scws2_free(context); }
};
using ScwsHandle = std::unique_ptr<std::remove_pointer_t<scws2_t>, ScwsDeleter>;

// One immutable dictionary source; clone() serializes access to its mutable error state.
// Clones own independent contexts and share the source's reference-counted dictionary data.
class ScwsSource {
    Xapian::TermGenerator owner_;
    std::mutex mutex_;

  public:
    explicit ScwsSource(const char *dictionary = nullptr, bool memory = false);
    ScwsHandle clone();
    ScwsSource(const ScwsSource &) = delete;
    ScwsSource &operator=(const ScwsSource &) = delete;
};
void initialize_scws2();
void configure_scws2(Xapian::QueryParser &parser);
void configure_scws2(Xapian::TermGenerator &generator);
} // namespace xs
