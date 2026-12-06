#pragma once

// 同一个好友 / 加群申请被平台连推数次时只处理第一次。
//
// 2026-12-06 NapCat（v4.15.13）在 110 毫秒内把同一个好友申请推了三次，骰娘每次都
// 提交一次同意，并给骰主发三条「好友申请」通知（骰主反馈已发生多次）。重推的几次
// flag 是否相同无法确认，所以不按 flag 认：同一适配器、同一申请人、同一个群、相同
// 验证信息的申请，60 秒内只放行一次。

#include "adapter_interface.h"

#include <chrono>
#include <map>
#include <mutex>
#include <string>

namespace dice {

class RequestEventDedupe {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds kWindow{60};

    /// 不是申请事件，或 60 秒内没见过同一个申请时返回 true。
    bool firstSeen(const BotEvent& ev, Clock::time_point now = Clock::now()) {
        if (ev.type != EventType::kFriendRequest && ev.type != EventType::kGroupRequest) return true;
        const std::string key = ev.adapterId + '\x1f' + std::to_string(static_cast<int>(ev.type)) + '\x1f' +
            ev.subType + '\x1f' + ev.groupId + '\x1f' + ev.userId + '\x1f' + ev.comment;
        std::lock_guard lock(mutex_);
        for (auto it = seen_.begin(); it != seen_.end();) {
            if (now - it->second >= kWindow) it = seen_.erase(it);
            else ++it;
        }
        return seen_.try_emplace(key, now).second;
    }

private:
    std::mutex mutex_;
    std::map<std::string, Clock::time_point> seen_;
};

}  // namespace dice
