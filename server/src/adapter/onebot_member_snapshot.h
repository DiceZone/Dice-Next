#pragma once
#include "../common/legacy_lua_event.h"
#include <nlohmann/json.hpp>
#include <map>
#include <optional>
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
inline std::string id(const nlohmann::json& row);
// 部分协议端（如 NapCat）在群成员资料中提供平台机器人标记。只认目标本人的布尔字段。
inline std::optional<bool> robotFlag(const nlohmann::json& row, const std::string& user, const std::string& group) {
    const auto it = row.find("is_robot");
    if (it == row.end() || !it->is_boolean() || (row.contains("user_id") && id(row) != user)) return {};
    if (row.contains("group_id") && !group.empty()) {
        const auto& gid = row["group_id"];
        if ((gid.is_string() ? gid.get<std::string>() : gid.dump()) != group) return {};
    }
    return it->get<bool>();
}
struct Snapshot {
    std::vector<std::string> ids;
    std::unordered_map<std::string, std::string> names;
    std::unordered_map<std::string, bool> robots;

    // 群消息和单人查询可更新称呼，但不能把发过言的人当成完整成员列表。
    void remember(const std::string& user, const nlohmann::json& member, const std::string& group = {}) {
        if (!positiveQQId(user) || (names.size() >= 10000 && !names.contains(user))) return;
        auto name = displayName(member);
        if (!name.empty()) names[user] = std::move(name);
        if (robots.size() < 10000 || robots.contains(user)) {
            if (auto flag = robotFlag(member, user, group)) robots[user] = *flag;
        }
    }
};
inline std::string id(const nlohmann::json& row) {
    if (!row.is_object() || !row.contains("user_id")) return {};
    const auto& value = row["user_id"];
    const auto text = value.is_string() ? value.get<std::string>() : value.is_number_integer() ? value.dump() : std::string();
    return positiveQQId(text) ? text : std::string();
}
// 离群后再查询通常已查不到，只取本适配器、本群、本次入群期间的成员资料。
inline std::optional<bool> membershipRobotFlag(std::map<std::string, Snapshot>& groups, const std::string& group,
        const std::string& user, const nlohmann::json& notice, bool joining) {
    if (!positiveQQId(group) || !positiveQQId(user)) return {};
    std::optional<bool> result;
    if (const auto it = groups.find(group); it != groups.end()) {
        const auto previous = it->second.robots.extract(user);
        if (!joining && !previous.empty()) result = previous.mapped();
    }
    // 不看操作者、接收方或昵称。资料冲突时优先避免误罚。
    auto combine = [&](const nlohmann::json& row) {
        if (id(row) != user) return;
        if (auto flag = robotFlag(row, user, group); flag && (!result || *flag)) result = flag;
    };
    combine(notice);
    for (const char* key : {"member", "group_member"}) {
        auto member = notice.find(key);
        if (member != notice.end()) combine(*member);
    }
    if (joining && result && groups[group].robots.size() < 10000) groups[group].robots[user] = *result;
    return result;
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
inline Snapshot snapshot(const nlohmann::json& rows, const std::string& group = {}) {
    Snapshot result;
    if (!rows.is_array() || rows.size() > 10000) return result;
    for (const auto& row : rows) {
        const auto user = id(row);
        if (user.empty() || result.names.count(user)) continue;
        result.ids.push_back(user);
        result.names[user] = displayName(row);
        if (!group.empty()) {
            if (auto flag = robotFlag(row, user, group)) result.robots[user] = *flag;
        }
    }
    return result;
}
} // namespace dice::onebot_members
