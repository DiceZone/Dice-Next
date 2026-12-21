#pragma once
// ─── Dice!Next — 出站消息确认与本号副本识别 ─────────────────────
// 每条经协议端发出的消息从提交起登记在这里，直到平台确认（接口回应带消息号，
// 或平台推回骰娘账号自己的这条消息）。确认之后才记入聊天窗口，所以窗口里的
// 骰娘发言就是平台真正收下的那些，不论是指令回复、定时任务、欢迎词还是插件。
//
// 平台推回的副本可能比接口回应早到，也可能晚到很多（托管协议端要先签名、
// 上传图片）。两者任一先到即算确认；副本靠消息号认，缺消息号时按
// 「同一会话 + 去掉 CQ 码后的文字 + 图片张数」认。认出来的副本不再当作
// 「骰娘账号在其他客户端发的消息」重复记录，也不会被自响应当成指令。

#include "adapter_interface.h"

#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <vector>

namespace dice {

class OutgoingTracker {
public:
    enum class Outcome { kSent, kFailed, kUnconfirmed };
    using Notify = std::function<void(Outcome, const std::string& messageId, const std::string& error)>;

    // 提交后等平台确认的最长时间；超过即报「未确认是否送达」。
    static constexpr int64_t kConfirmSeconds = 120;
    // 确认之后继续等平台副本的时间，副本到了就吞掉，不当成别处发的消息。
    static constexpr int64_t kEchoSeconds = 120;
    static constexpr size_t kLimit = 1024;

    struct Send {
        Message record;     // 确认后写入聊天窗口的内容（id 在确认时填入）
        std::string scope;  // "g:<群号>" / "p:<对方号>"
        std::string text;   // normalizeEcho 后的文字
        int images = 0;
        Notify notify;      // 可选：面板发送要知道结果
    };

    // 确认后要在锁外做的事：记录聊天窗口、通知面板。
    struct Event {
        Message record;
        bool recordIt = false;
        Notify notify;
        Outcome outcome = Outcome::kSent;
        std::string messageId;
        std::string error;
    };

    void submit(const std::string& requestId, Send send, int64_t now) {
        std::lock_guard lock(mutex_);
        while (entries_.size() >= kLimit) entries_.pop_front();
        entries_.push_back(Entry{requestId, std::move(send), now, 0, false, false, {}});
    }

    // 接口提交失败（未连接等）：不会有回应，直接撤销登记，不通知。
    void cancel(const std::string& requestId) {
        std::lock_guard lock(mutex_);
        entries_.remove_if([&](const Entry& e) { return e.requestId == requestId && !e.confirmed; });
    }

    // 本地图片发送失败后改用 base64 重发：沿用同一条登记。
    void retried(const std::string& oldId, const std::string& newId) {
        std::lock_guard lock(mutex_);
        for (auto& e : entries_) if (e.requestId == oldId && !e.confirmed) e.requestId = newId;
    }

    bool tracks(const std::string& requestId) const {
        std::lock_guard lock(mutex_);
        for (const auto& e : entries_) if (e.requestId == requestId) return true;
        return false;
    }

    std::vector<Event> answered(const std::string& requestId, bool ok, const std::string& messageId,
                                const std::string& error, int64_t now) {
        std::vector<Event> out;
        std::lock_guard lock(mutex_);
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->requestId != requestId) continue;
            if (it->confirmed) {
                if (it->messageId.empty()) it->messageId = messageId;
                return out;
            }
            if (!ok) {
                out.push_back(Event{{}, false, std::move(it->send.notify), Outcome::kFailed, {}, error});
                entries_.erase(it);
                return out;
            }
            confirm(*it, messageId, now, out);
            return out;
        }
        return out;
    }

    // 骰娘账号自己的一条消息到达。是本程序发出的副本 → true（调用方丢弃它）。
    bool echo(const std::string& scope, const std::string& text, int images,
              const std::string& messageId, int64_t now, std::vector<Event>& out) {
        std::lock_guard lock(mutex_);
        Entry* match = nullptr;
        if (!messageId.empty())
            for (auto& e : entries_)
                if (!e.echoed && e.messageId == messageId && e.send.scope == scope) { match = &e; break; }
        if (!match)
            for (auto& e : entries_)
                // 协议端的副本消息号未必与接口回应的同号，所以文字相同也认。
                if (!e.echoed && e.send.scope == scope && e.send.text == text && e.send.images == images) {
                    match = &e;
                    break;
                }
        if (!match) return false;
        match->echoed = true;
        if (!match->confirmed) confirm(*match, messageId, now, out);
        return true;
    }

    std::vector<Event> sweep(int64_t now) {
        std::vector<Event> out;
        std::lock_guard lock(mutex_);
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (!it->confirmed && now - it->submittedAt >= kConfirmSeconds) {
                out.push_back(Event{std::move(it->send.record), false, std::move(it->send.notify),
                                    Outcome::kUnconfirmed, {}, {}});
                it = entries_.erase(it);
            } else if (it->confirmed && (it->echoed || now - it->confirmedAt >= kEchoSeconds)) {
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        return out;
    }

    size_t size() const {
        std::lock_guard lock(mutex_);
        return entries_.size();
    }

private:
    struct Entry {
        std::string requestId;
        Send send;
        int64_t submittedAt = 0;
        int64_t confirmedAt = 0;
        bool confirmed = false;
        bool echoed = false;
        std::string messageId;
    };

    static void confirm(Entry& e, const std::string& messageId, int64_t now, std::vector<Event>& out) {
        e.confirmed = true;
        e.confirmedAt = now;
        if (e.messageId.empty()) e.messageId = messageId;
        Message record = e.send.record;
        record.id = e.messageId;
        out.push_back(Event{std::move(record), true, std::move(e.send.notify), Outcome::kSent, e.messageId, {}});
    }

    mutable std::mutex mutex_;
    std::list<Entry> entries_;
};

}  // namespace dice
