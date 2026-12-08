#pragma once
#include "../config/config_manager.h"
#include <unordered_map>

namespace dice::heart {
using AdapterKeys = std::unordered_map<std::string, std::string>;

struct ReportingSettings {
    AdapterKeys keys;
    bool automatic;
    bool enabled;
};

inline ReportingSettings reportingSettings(const ConfigManager& cfg) {
    ReportingSettings settings{};
    const auto adapters = cfg.get<json>("adapters", nullptr);
    if (adapters.is_array()) for (const auto& adapter : adapters) {
        if (!adapter.is_object()) continue;
        const auto id = adapter.find("id");
        if (id == adapter.end() || (!id->is_string() && !id->is_number_integer())) continue;
        const auto adapterId = id->is_string() ? id->get<std::string>() : id->dump();
        auto key = adapter.find("heart_api_key");
        if (key == adapter.end()) key = adapter.find("heartApiKey");
        if (!adapterId.empty() && key != adapter.end() && key->is_string() &&
            key->get_ref<const std::string&>().find_first_not_of(" \t\r\n") != std::string::npos)
            settings.keys.emplace(adapterId, key->get<std::string>());
    }
    const auto preference = cfg.get<json>("dice/heart_enabled", nullptr);
    settings.automatic = !preference.is_boolean();
    settings.enabled = settings.automatic ? !settings.keys.empty() : preference.get<bool>();
    return settings;
}
} // namespace dice::heart
