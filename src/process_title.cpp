#include "process_title.hpp"
#include <algorithm>
#include <cstring>
#include <vector>
#ifdef __linux__
#include <sys/prctl.h>
#endif

extern char **environ;

namespace xs {
namespace {
char **arguments = nullptr;
char *title = nullptr;
std::size_t capacity = 0;
// Own the relocated environment for the process lifetime, including fork children.
std::vector<std::string> environment;
std::vector<char *> environment_pointers;
} // namespace

void initialize_process_title(int argc, char **argv) {
    if (argc < 1 || !argv || !argv[0])
        return;
    char *end = argv[0] + std::strlen(argv[0]) + 1;
    for (int i = 1; i < argc && argv[i] == end; ++i)
        end = argv[i] + std::strlen(argv[i]) + 1;
    for (char **entry = environ; entry && *entry; ++entry) {
        if (*entry == end)
            end = *entry + std::strlen(*entry) + 1;
        environment.emplace_back(*entry);
    }
    environment_pointers.reserve(environment.size() + 1);
    for (auto &entry : environment)
        environment_pointers.push_back(entry.data());
    environment_pointers.push_back(nullptr);
    environ = environment_pointers.data();
    arguments = argv;
    title = argv[0];
    capacity = static_cast<std::size_t>(end - title);
}

void set_process_title(const std::string &role) noexcept {
    constexpr char prefix[] = "xunsearch2: ";
    if (title && capacity) {
        std::memset(title, 0, capacity);
        const auto prefix_size = std::min(sizeof(prefix) - 1, capacity - 1);
        std::memcpy(title, prefix, prefix_size);
        std::memcpy(title + prefix_size, role.data(),
                    std::min(role.size(), capacity - 1 - prefix_size));
        arguments[1] = nullptr;
    }
#ifdef __linux__
    // Also label tools that display comm rather than the full command line.
    char name[16] = "xs2: ";
    std::memcpy(name + 5, role.data(), std::min(role.size(), sizeof(name) - 6));
    prctl(PR_SET_NAME, name, 0, 0, 0);
#endif
}
} // namespace xs
