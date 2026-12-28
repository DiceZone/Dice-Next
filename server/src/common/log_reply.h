#pragma once
#include "../i18n/i18n.h"
#include <string_view>

namespace dice::log_reply {
// Shared by command dispatch, the editor and its synthetic preview. Keep the
// old meaning of {name} per reply; {log_name} is always the session title.
struct Spec {
    std::string_view key;
    const char* command;
    bool legacyName;
    bool legacyId = false;
};
inline constexpr Spec sessions[] = {
    {"log.new", ".log new", true}, {"log.exists", ".log new", true},
    {"log.on", ".log on", true}, {"log.resumed", ".log on", true},
    {"log.already_on", ".log on", true, true}, {"log.off", ".log off", false},
    {"log.ended", ".log end", false}, {"log.halted", ".log halt", false},
    {"log.switched", ".log set", true}, {"log.status", ".log", true, true}, {"log.paused_status", ".log", true, true},
};
inline const Spec* find(std::string_view key) {
    for (const auto& spec : sessions) if (spec.key == key) return &spec;
    return nullptr;
}
inline I18n::Args args(const Spec& spec, int id, const std::string& title, int count) {
    const auto number = std::to_string(id);
    const auto name = title.empty() ? "log" + number : title;
    I18n::Args values{{"log_name", name}, {"log_id", number}, {"count", std::to_string(count)},
                      {"game.log_name", name}};
    if (spec.legacyName) values["name"] = name;
    if (spec.legacyId) values["id"] = number;
    return values;
}
} // namespace dice::log_reply
