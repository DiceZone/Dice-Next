#pragma once
#include "onebot_member_snapshot.h"
#include <chrono>
#include <string>
#include <unordered_map>

namespace dice::onebot_members {
/// 群成员身份（owner / admin / member）的短期缓存。
///
/// 身份会变：管理员被撤、群主转让都可能收不到通知。所以查到的结果只在一段时间内有效，
/// 过期就当作不知道、重新查询，不能一直沿用到重启。线程安全由持有者负责。
class RoleCache {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kTtl = std::chrono::minutes(10);
    static constexpr std::size_t kGroupMemberLimit = 10000;

    void put(const std::string& group, const std::string& user, const std::string& role,
             Clock::time_point now = Clock::now()) {
        if (group.empty() || user.empty() || role.empty()) return;
        auto& members = groups_[group];
        if (members.size() >= kGroupMemberLimit && !members.count(user))
            std::erase_if(members, [&](const auto& entry) { return expired(entry.second, now); });
        if (members.size() >= kGroupMemberLimit && !members.count(user)) return;
        members[user] = {role, now};
    }

    /// 收下完整成员列表。普通成员不逐个存，只改正已有的记录。
    void putList(const std::string& group, const nlohmann::json& rows, Clock::time_point now = Clock::now()) {
        if (group.empty() || !rows.is_array()) return;
        for (const auto& row : rows) {
            const auto user = id(row);
            const auto role = roleOf(row);
            if (user.empty() || role.empty()) continue;
            const auto known = groups_.find(group);
            if (role != "member" || (known != groups_.end() && known->second.count(user))) put(group, user, role, now);
        }
    }

    /// 不知道或已过期时返回空。
    std::string get(const std::string& group, const std::string& user, Clock::time_point now = Clock::now()) const {
        const auto members = groups_.find(group);
        if (members == groups_.end()) return {};
        const auto entry = members->second.find(user);
        return entry == members->second.end() || expired(entry->second, now) ? std::string() : entry->second.role;
    }

    /// 群管理员设置／取消通知。认不出是谁时，整个群都重新查。
    void adminChanged(const std::string& group, const std::string& user, const std::string& subType,
                      Clock::time_point now = Clock::now()) {
        if (!positiveQQId(user)) { groups_.erase(group); return; }
        if (subType == "set") put(group, user, "admin", now);
        else if (subType == "unset") put(group, user, "member", now);
        else forget(group, user);
    }

    void forget(const std::string& group, const std::string& user) {
        const auto members = groups_.find(group);
        if (members != groups_.end()) members->second.erase(user);
    }

    static std::string roleOf(const nlohmann::json& member) {
        if (!member.is_object()) return {};
        const auto role = member.find("role");
        return role != member.end() && role->is_string() ? role->get<std::string>() : std::string();
    }

private:
    struct Entry { std::string role; Clock::time_point at; };
    static bool expired(const Entry& entry, Clock::time_point now) { return now - entry.at >= kTtl; }
    std::unordered_map<std::string, std::unordered_map<std::string, Entry>> groups_;
};

/// 群消息里发送者的身份；空表示不知道。
///
/// openopq（内置登录）至 v1.3.2 把每个人都写成 member，群主和管理员也一样，所以它说 member 时
/// 不能当真，以查到的为准；它说 owner / admin 时可信。
inline std::string senderRole(const std::string& reported, bool openopq, const std::string& known) {
    if (!reported.empty() && !(openopq && reported == "member")) return reported;
    return known;
}

/// 单人查询回应里的身份。只接受本次查询的群和成员。
inline std::string queriedRole(const nlohmann::json& response, const std::string& group, const std::string& user) {
    const auto* member = queriedMember(response, group, user);
    return member ? RoleCache::roleOf(*member) : std::string();
}
} // namespace dice::onebot_members
