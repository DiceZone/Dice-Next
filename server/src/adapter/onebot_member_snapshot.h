#pragma once
#include "../common/legacy_lua_event.h"
#include <nlohmann/json.hpp>
#include <set>
#include <unordered_map>
#include <vector>

namespace dice::onebot_members {
inline std::string displayName(const nlohmann::json& member) {
    for (const auto key : {"card", "nickname"}) {
        const auto it = member.find(key);
        if (it != member.end() && it->is_string() && !it->get_ref<const std::string&>().empty())
            return it->get<std::string>();
    }
    return {};
}
struct Snapshot {
    std::vector<std::string> ids;
    std::unordered_map<std::string, std::string> names;

    // 群消息和单人查询可更新称呼，但不能把发过言的人当成完整成员列表。
    void remember(const std::string& user, const nlohmann::json& member) {
        if (!positiveQQId(user) || (names.size() >= 10000 && !names.contains(user))) return;
        auto name = displayName(member);
        if (!name.empty()) names[user] = std::move(name);
    }
};
inline std::string id(const nlohmann::json& row) {
    if (!row.is_object() || !row.contains("user_id")) return {};
    const auto& value = row["user_id"];
    const auto text = value.is_string() ? value.get<std::string>() : value.is_number_integer() ? value.dump() : std::string();
    return positiveQQId(text) ? text : std::string();
}
// OneBot 返回 data，Milky 返回 data.member。只接受本次查询的群和成员。
inline const nlohmann::json* queriedMember(const nlohmann::json& response, const std::string& group, const std::string& user) {
    if (!response.is_object() || !response.contains("data") || !response["data"].is_object()
        || (response.contains("status") && response["status"] != "ok")
        || (response.contains("retcode") && response["retcode"] != 0)) return nullptr;
    const auto& data = response["data"];
    const auto& member = data.contains("member") ? data["member"] : data;
    if (user.empty() || id(member) != user) return nullptr;
    if (member.contains("group_id")) {
        const auto& gid = member["group_id"];
        if ((gid.is_string() ? gid.get<std::string>() : gid.dump()) != group) return nullptr;
    }
    return &member;
}
inline std::string queriedName(const nlohmann::json& response, const std::string& group, const std::string& user) {
    const auto* member = queriedMember(response, group, user);
    return member ? displayName(*member) : std::string();
}
inline std::vector<std::string> ids(const nlohmann::json& rows) {
    std::vector<std::string> result; std::set<std::string> seen;
    if (!rows.is_array() || rows.size() > 10000) return result;
    for (const auto& row : rows) { const auto user = id(row); if (!user.empty() && seen.insert(user).second) result.push_back(user); }
    return result;
}
inline std::string name(const nlohmann::json& rows, const std::string& user) {
    if (!rows.is_array() || rows.size() > 10000) return {};
    for (const auto& row : rows) if (id(row) == user) return displayName(row);
    return {};
}
inline Snapshot snapshot(const nlohmann::json& rows) {
    Snapshot result;
    if (!rows.is_array() || rows.size() > 10000) return result;
    for (const auto& row : rows) {
        const auto user = id(row);
        if (user.empty() || result.names.count(user)) continue;
        result.ids.push_back(user);
        result.names[user] = displayName(row);
    }
    return result;
}
} // namespace dice::onebot_members
