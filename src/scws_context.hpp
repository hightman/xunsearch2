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
    ScwsSource(ScwsHandle context, const std::string &overlay);
    ScwsHandle clone();
    ScwsSource(const ScwsSource &) = delete;
    ScwsSource &operator=(const ScwsSource &) = delete;
};
void initialize_scws2();
std::size_t cached_scws2_sources();
void prune_scws2_sources();
ScwsHandle project_scws2(const std::string &snapshot = "");
void validate_dictionary(const std::string &path);
void configure_scws2(Xapian::QueryParser &parser, const std::string &snapshot = "");
void configure_scws2(Xapian::TermGenerator &generator, const std::string &snapshot = "");
} // namespace xs
