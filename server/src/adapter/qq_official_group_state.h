#pragma once
#include "qq_official_protocol.h"
#include <map>
#include <deque>

namespace dice {

// One instance per adapter and native group OpenID, guarded by metaMu_.
// Merge individual permission changes, including those received while GET was in flight.
struct QQGroupState {
    json snapshot = json::object();
    struct Stamp { int64_t time = 0; uint64_t revision = 0; };
    std::map<std::string, Stamp> stamps;
    uint64_t revision = 0;
    static bool knownPermission(const std::string& key) {
        return key == "remove_member" || key == "recall_others_message" || key == "at_all_members";
    }
    static void setPermission(json& data, const std::string& key, const json& value) {
        auto& list = data["admin_permissions"];
        if (!list.is_array()) list = json::array();
        for (auto& item : list) {
            if (qqprotocol::text(item, "permission") == key) { item["group_authorized"] = value; return; }
        }
        list.push_back({{"permission", key}, {"group_authorized", value}});
    }
    bool authorized(const std::string& permission) const {
        const auto role = qqprotocol::text(snapshot, "member_role");
        if (role != "admin" && role != "owner") return false;
        const auto list = snapshot.find("admin_permissions");
        if (list == snapshot.end() || !list->is_array()) return false;
        for (const auto& item : *list)
            if (qqprotocol::text(item, "permission") == permission)
                return item.contains("group_authorized") && item["group_authorized"] == true;
        return false;
    }
    void apply(const std::string& type, const json& d, int64_t time) {
        auto accept = [&](const std::string& key) {
            auto& s = stamps[key];
            if (time < s.time) return false;
            s = {time, ++revision};
            return true;
        };
        if (type == "GROUP_BOT_PROACTIVE_MSG_CHANGE") {
            if (d.contains("allow_proactive_msg") && d["allow_proactive_msg"].is_boolean() && accept("allow_proactive_msg"))
                snapshot["allow_proactive_msg"] = d["allow_proactive_msg"];
        } else if (type == "GROUP_BOT_RECV_SCOPE_CHANGE") {
            const auto scope = qqprotocol::text(d, "recv_msg_setting");
            if ((scope == "all" || scope == "only_mention" || scope == "mention_and_context") && accept("recv_msg_setting"))
                snapshot["recv_msg_setting"] = scope;
        } else if (type == "GROUP_MEMBER_ROLE_CHANGE") {
            const auto role = qqprotocol::text(d, "member_role");
            if ((role != "admin" && role != "owner" && role != "member") || !accept("member_role")) return;
            snapshot["member_role"] = role;
            snapshot["member_openid"] = qqprotocol::text(d, "member_openid");
            // A missing role-change snapshot must not carry grants across a demotion.
            auto old = snapshot.value("admin_permissions", json::array());
            snapshot["admin_permissions"] = json::array();
            for (const auto key : {"remove_member", "recall_others_message", "at_all_members"}) {
                const bool newer = !accept(key);
                if (role == "member" || (!newer && !d.contains("admin_permissions"))) continue;
                const auto& list = newer ? old : d["admin_permissions"];
                if (!list.is_array()) continue;
                for (const auto& item : list)
                    if (qqprotocol::text(item, "permission") == key && item.contains("group_authorized") && item["group_authorized"].is_boolean())
                        setPermission(snapshot, key, item["group_authorized"]);
            }
        } else if (type == "GROUP_BOT_PERMISSION_CHANGE" && d.contains("changes") && d["changes"].is_array()) {
            for (const auto& item : d["changes"]) {
                const auto key = qqprotocol::text(item, "permission");
                if (knownPermission(key) && item.contains("enabled") && item["enabled"].is_boolean() && accept(key))
                    setPermission(snapshot, key, item["enabled"]);
            }
        }
    }
    void merge(json data, uint64_t started) {
        if (!data.is_object()) return;
        if (stamps["member_role"].revision > started) {
            data["admin_permissions"] = snapshot["admin_permissions"];
            data["member_openid"] = snapshot["member_openid"];
        }
        for (auto key : {"member_role", "allow_proactive_msg", "recv_msg_setting"})
            if (stamps[key].revision > started) data[key] = snapshot[key];
        if (snapshot.contains("admin_permissions") && snapshot["admin_permissions"].is_array())
            for (const auto& item : snapshot["admin_permissions"]) {
                const auto key = qqprotocol::text(item, "permission");
                if (knownPermission(key) && stamps[key].revision > started && item.contains("group_authorized"))
                    setPermission(data, key, item["group_authorized"]);
            }
        snapshot = std::move(data);
    }
};

} // namespace dice
