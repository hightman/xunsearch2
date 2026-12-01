#pragma once
#include <string>
#include <vector>
namespace xs {
struct PhoneticForm {
    std::string full, initials, fuzzy;
    bool chinese = false;
};
std::vector<PhoneticForm> phonetics(const std::string &text);
std::string fuzzy_initials(std::string text);
std::string auxiliary_recipe();
} // namespace xs
