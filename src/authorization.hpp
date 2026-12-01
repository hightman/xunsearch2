#pragma once
#include "storage.hpp"
namespace xs {
json make_password_record(const json &password);
bool set_project_password(Store &store, const json &record);
json authorization_info(Store &store, const std::string &project);
void authorize_project(const Config &config, const Request &request, const std::string &project,
                       Store &store);
void authorize_service(const Config &config, const Request &request, bool documentation = false);
} // namespace xs
