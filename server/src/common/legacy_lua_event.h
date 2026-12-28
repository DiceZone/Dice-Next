#pragma once
#include <charconv>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>

namespace dice {
inline std::optional<int64_t> positiveQQId(const std::string& text) {
    int64_t value = 0;
    if (text.empty()) return std::nullopt;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value <= 0) return std::nullopt;
    return value;
}
struct LuaEventOrigin {
    std::string platform, adapterId, groupId, userId, pluginId;
    bool virtualEvent = false;
};
}
