#pragma once
#include <filesystem>
#include <nlohmann/json_fwd.hpp>

namespace dice::storage_usage {
// These paths come only from the running core. Never accept a path over HTTP.
struct Locations {
    std::filesystem::path root, database, binary;
};
std::filesystem::path coreBinary();
nlohmann::json scan(const Locations& paths, const nlohmann::json& request);
}
