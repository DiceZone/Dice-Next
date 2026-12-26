#pragma once

#include "scoped_settings.h"
#include <string_view>

namespace dice::group_event_rules {

using json = nlohmann::json;

// 在修改任何层级前，按旧规则计算该层实际生效的行为。旧版邀请人开关
// 可能处于被主开关屏蔽的状态，拆分后不能让它突然开始处罚。
template<class PlatformFor>
bool upgrade(json& all, PlatformFor platformFor) {
    if (!all.contains("dice") || !all["dice"].is_object()) return false;
    auto& settings = all["dice"];
    const bool kick = !settings.contains("listen_other_dice_kick");
    const bool mute = !settings.contains("leave_on_mute");
    if (!kick && !mute) return false;

    const auto before = all;
    const auto& global = before.at("dice");
    auto upgradeScope = [&](json& local, const json& parent, bool root) {
        auto split = [&](const char* primary, const char* secondary, const char* inviter) {
            const bool inherited = parent.value(primary, false);
            const bool enabled = local.value(primary, inherited);
            if ((root || local.contains(primary)) && !local.contains(secondary))
                local[secondary] = enabled;
            const bool oldInviter = parent.value(inviter, false);
            const bool effective = enabled && local.value(inviter, oldInviter);
            if (root || local.contains(inviter) || effective != (inherited && oldInviter))
                local[inviter] = effective;
        };
        if (kick) split("listen_group_kick", "listen_other_dice_kick", "kicked_ban_inviter");
        if (mute) split("listen_group_ban", "leave_on_mute", "banned_ban_inviter");
    };
    upgradeScope(settings, json::object(), true);
    if (!settings.contains("scoped_overrides") || !settings["scoped_overrides"].is_object()) return true;
    auto& overrides = settings["scoped_overrides"];
    for (const char* scope : {"adapter", "account"}) {
        if (!overrides.contains(scope) || !overrides[scope].is_object()) continue;
        for (auto& [id, entry] : overrides[scope].items()) {
            if (!entry.contains("dice") || !entry["dice"].is_object()) continue;
            if (std::string_view(scope) == "account") {
                const auto parent = scoped_settings::resolveSection(before, "dice", platformFor(id), "");
                upgradeScope(entry["dice"], parent, false);
            } else {
                upgradeScope(entry["dice"], global, false);
            }
        }
    }
    return true;
}

} // namespace dice::group_event_rules
