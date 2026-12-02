#pragma once
// ─── Dice!Next — recent conversations (GET /api/chat/recent) ──
// The newest message of every group / private chat, newest conversation
// first, for the client's "Active" chat list. Fed from the in-memory chat
// window and, when chat history is saved, from the latest rows of chat.db.
// Each conversation also lists when its recent incoming messages arrived,
// so a client can count the ones its user has not read.

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace dice::chat_recent {

struct Entry {
    std::string platform;
    std::string scope;     // group id, or "private:<userId>"
    std::string sender;
    std::string userId;
    std::string content;
    bool self = false;
    bool recalled = false;
    int64_t time = 0;      // unix seconds
    int64_t order = 0;     // tie-breaker for equal times (row id / sequence)
    std::string adapterId; // bot account that received or sent it ("" = unknown)
    std::string msgId;     // platform message id ("" for the bot's own lines)
};

/// "<platform>:<scope>" (the chat window key) → platform and scope.
inline bool splitKey(const std::string& key, std::string& platform, std::string& scope) {
    const auto colon = key.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= key.size()) return false;
    platform = key.substr(0, colon);
    scope = key.substr(colon + 1);
    return true;
}

/// Keeps, per conversation, the newest message it is offered and the times
/// of its incoming messages.
class Collector {
public:
    /// Incoming-message times listed per conversation (enough to show "99+").
    static constexpr size_t kTimesCap = 100;

    Collector() = default;
    /// Two bots in one group each record every message. With an account, the
    /// conversations on that account's platform keep only its own lines
    /// (and lines recorded before accounts were tracked).
    Collector(std::string account, std::string accountPlatform)
        : account_(std::move(account)), accountPlatform_(std::move(accountPlatform)) {}

    void offer(Entry e) {
        if (e.platform.empty() || e.scope.empty()) return;
        if (!account_.empty() && e.platform == accountPlatform_
            && !e.adapterId.empty() && e.adapterId != account_)
            return;
        const std::string key = e.platform + '\x1f' + e.scope;
        auto& conv = convs_[key];
        // The chat window and chat.db hold the same messages when history is saved.
        const std::string sig = e.msgId.empty()
            ? e.adapterId + '\x1f' + std::to_string(e.time) + '\x1f' + e.userId + '\x1f' + e.content
            : e.adapterId + '\x1f' + e.msgId;
        if (!conv.seen.insert(sig).second) return;
        if (!e.self && !e.recalled) conv.times.push_back(e.time);
        if (!conv.has || e.time > conv.best.time ||
            (e.time == conv.best.time && e.order > conv.best.order)) {
            conv.best = std::move(e);
            conv.has = true;
        }
    }

    /// Newest conversation first, at most @p limit:
    /// {platform, kind: group|private, id, time, sender, userId, self, recalled,
    ///  preview, times: [unix seconds of incoming messages, newest first]}.
    nlohmann::json json(size_t limit) const {
        std::vector<const Conv*> all;
        all.reserve(convs_.size());
        for (const auto& [_, c] : convs_) if (c.has) all.push_back(&c);
        std::sort(all.begin(), all.end(), [](const Conv* a, const Conv* b) {
            return a->best.time != b->best.time ? a->best.time > b->best.time
                                                : a->best.order > b->best.order;
        });
        if (all.size() > limit) all.resize(limit);
        nlohmann::json out = nlohmann::json::array();
        static const std::string kPrivate = "private:";
        for (const Conv* c : all) {
            const Entry& e = c->best;
            std::vector<int64_t> times = c->times;
            std::sort(times.begin(), times.end(), std::greater<int64_t>());
            if (times.size() > kTimesCap) times.resize(kTimesCap);
            const bool isPrivate = e.scope.rfind(kPrivate, 0) == 0;
            out.push_back({
                {"platform", e.platform},
                {"kind", isPrivate ? "private" : "group"},
                {"id", isPrivate ? e.scope.substr(kPrivate.size()) : e.scope},
                {"time", e.time},
                {"sender", e.sender},
                {"userId", e.userId},
                {"self", e.self},
                {"recalled", e.recalled},
                {"preview", e.content},
                {"times", times},
            });
        }
        return out;
    }

private:
    struct Conv {
        Entry best;
        bool has = false;
        std::vector<int64_t> times;
        std::set<std::string> seen;
    };
    std::string account_;
    std::string accountPlatform_;
    std::map<std::string, Conv> convs_;
};

}  // namespace dice::chat_recent
