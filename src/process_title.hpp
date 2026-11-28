#pragma once
#include <string>

namespace xs {
// Initialize once in main, before starting threads. Arguments remain readable
// until the first set_process_title call; copy needed arguments before setting it.
void initialize_process_title(int argc, char **argv);
void set_process_title(const std::string &role) noexcept;
} // namespace xs
