#pragma once
#include "../adapter/adapter_interface.h"
#include "../common/logger.h"
#include <algorithm>
#include <array>
#include <memory>
#include <vector>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace dice::aichat {

enum class TurnAction { Reply, Wait, Skip, Recheck, DropFirst };

// The anchor owns the task and its permissions. The decision may address another speaker.
/// 回复之后，对方可以不 @ 继续说的时长，以及最多判断几轮；任一项为 0 = 关闭。
struct FollowLimits {
    std::chrono::seconds window{90};
    int rounds = 4;
    bool enabled() const { return window.count() > 0 && rounds > 0; }
};

class ConversationTurns {
public:
    using Clock = std::chrono::steady_clock;
    using Key = std::array<std::string, 4>; // platform, adapter, group, role (empty = regular chat)
    using Task = std::function<TurnAction(const std::vector<Message>&, bool, const std::function<bool()>&)>;
    using Schedule = std::function<bool(Clock::time_point, std::function<void()>)>;
    explicit ConversationTurns(Schedule schedule, std::function<Clock::time_point()> now = Clock::now,
                               std::function<FollowLimits()> limits = [] { return FollowLimits{}; })
        : schedule_(std::move(schedule)), now_(std::move(now)), limits_(std::move(limits)) {}

    // 刚和骰娘说过话的人，接下来几句可以不 @ 就参与判断；别人插话不算接续。
    // 返回正在对话的角色（空字符串 = 骰娘）。
    std::optional<std::string> follows(const Key& room, const std::string& senderId) {
        const bool allowed = limits_().enabled();
        std::lock_guard lock(mutex_);
        prune();
        std::optional<std::string> role;
        Clock::time_point last = Clock::time_point::min();
        for (const auto& [key, state] : states_) {
            if (key[0] != room[0] || key[1] != room[1] || key[2] != room[2] || state.touched < last) continue;
            const bool speaking = std::any_of(state.lines.begin(), state.lines.end(),
                [&](const Entry& e) { return e.message.senderId == senderId; });
            // 跑团角色在场时，同一场景里的其他玩家也可以接话，但次数同样有限。
            if (state.away.contains(senderId)) continue;
            if (!speaking && !(allowed && (live(state.partners, senderId) || (!state.role.empty() && live(state.partners, {}))))) continue;
            role = state.role;
            last = state.touched;
        }
        return role;
    }

    /// 刚和骰娘说过话的人转而 @ 了别的群友：之后的发言不再算接续，需要重新 @ 或引用。
    void turnAway(const Key& room, const std::string& senderId) {
        std::lock_guard lock(mutex_);
        for (auto& [key, state] : states_) {
            if (key[0] != room[0] || key[1] != room[1] || key[2] != room[2]) continue;
            state.partners.erase(senderId);
            if (!state.lines.empty()) state.away.insert(senderId);   // 正在生成的回复不会再把这个人加回来
        }
    }

    // 最近一次对话用的角色，用于引用骰娘消息时判断由谁来接。
    std::optional<std::string> currentRole(const Key& room) {
        std::lock_guard lock(mutex_);
        prune();
        std::optional<std::string> role;
        Clock::time_point last = Clock::time_point::min();
        for (const auto& [key, state] : states_) {
            if (key[0] == room[0] && key[1] == room[1] && key[2] == room[2] && state.touched >= last) {
                role = state.role;
                last = state.touched;
            }
        }
        return role;
    }

    bool offer(const Key& key, const Message& message, Task task, uint64_t observation = 0, bool direct = false) {
        std::lock_guard lock(mutex_);
        prune();
        if (!states_.contains(key) && states_.size() >= 128) return false;
        auto& state = states_[key];
        if (!message.id.empty())
            for (const auto& entry : state.lines) if (entry.message.id == message.id) return true;
        if (state.lines.size() >= 24) return false;
        auto time = now_();
        bool first = state.lines.empty();
        state.lines.push_back({message, std::make_shared<Task>(std::move(task)), time, observation ? observation : ++sequence_, direct});
        state.touched = time;
        state.away.erase(message.senderId);
        if (!first) return true;
        state.waited = false;
        state.role = key[3];
        state.updates = std::make_shared<std::deque<Update>>();
        return arm(key, time + quiet);
    }

    struct Update {
        std::string senderId, sender, text, quoted;
        std::vector<std::string> mentions;
        uint64_t sequence = 0;
        std::string messageId;
    };
    template<class ReadText>
    uint64_t observe(const Message& m, ReadText readText) {
        std::vector<std::shared_ptr<std::deque<Update>>> active;
        uint64_t sequence;
        {
            std::lock_guard lock(mutex_);
            sequence = ++sequence_;
            auto it = states_.lower_bound({m.platform, m.adapterId, m.targetId, ""});
            for (; it != states_.end() && it->first[0] == m.platform && it->first[1] == m.adapterId
                   && it->first[2] == m.targetId; ++it)
                if (it->second.updates) active.push_back(it->second.updates);
        }
        if (active.empty()) return sequence;
        const std::string text = readText();
        if (text.empty()) return sequence;
        auto quote = m.extra.find("quoted_message_id");
        Update update{m.senderId, m.senderName, text,
                      quote != m.extra.end() && quote->is_string() ? quote->get<std::string>() : std::string(),
                      m.atList, sequence, m.id};
        std::lock_guard lock(mutex_);
        for (auto& queue : active) {
            if (queue->size() == 16) queue->pop_front();
            queue->push_back(update);
        }
        return sequence;
    }
    /// 已读到的最后一条旁听发言；之后的才需要在发送前复核。
    uint64_t seen() { std::lock_guard lock(mutex_); return sequence_; }
    std::vector<Update> updates(const Key& key, size_t batchSize = 1, size_t selected = 0, uint64_t after = 0) {
        std::lock_guard lock(mutex_);
        auto it = states_.find(key);
        if (it == states_.end() || !it->second.updates) return {};
        const auto& state = it->second;
        if (selected >= state.lines.size()) return {};
        const auto end = state.lines.begin() + std::min(batchSize, state.lines.size());
        std::vector<Update> result;
        for (const auto& update : *state.updates) {
            if (update.sequence <= std::max(after, state.lines[selected].sequence)) continue;
            // An admitted supplement is already visible to the planner, even on platforms without IDs.
            if (std::any_of(state.lines.begin(), end, [&](const Entry& e) {
                return e.sequence == update.sequence || (!update.messageId.empty() && e.message.id == update.messageId);
            })) continue;
            result.push_back(update);
        }
        return result;
    }

    void resolvedRole(const Key& key, const std::string& role) {
        std::lock_guard lock(mutex_);
        if (auto it = states_.find(key); it != states_.end()) it->second.role = role;
    }

private:
    struct Entry { Message message; std::shared_ptr<Task> task; Clock::time_point at; uint64_t sequence; bool direct; };
    struct Partner { Clock::time_point expires{}; int left = 0; };
    using Partners = std::map<std::string, Partner>; // 空键 = 角色扮演场景中的其他玩家
    struct State {
        std::deque<Entry> lines;
        std::string role;
        Clock::time_point touched{};
        Partners partners;
        std::set<std::string> away;   // 等待回复期间转而和别人说话的人
        bool waited = false;
        std::shared_ptr<std::deque<Update>> updates;
    };
    static constexpr auto quiet = std::chrono::milliseconds(1300);
    bool live(const Partners& partners, const std::string& who) const {
        const auto it = partners.find(who);
        return it != partners.end() && it->second.left > 0 && it->second.expires > now_();
    }
    void prune() {
        for (auto& [key, state] : states_)
            std::erase_if(state.partners, [&](const auto& p) { return p.second.left <= 0 || p.second.expires <= now_(); });
        std::erase_if(states_, [](const auto& kv) { return kv.second.lines.empty() && kv.second.partners.empty(); });
    }
    // 回复过的人可以接着说；没有 @ 的发言每判断一轮用掉一次机会，被 @ 时重新计算。
    void settle(State& state, size_t consumed, bool replied) {
        const auto limits = limits_();
        std::map<std::string, bool> speakers;
        for (size_t i = 0; i < consumed; ++i) speakers[state.lines[i].message.senderId] |= state.lines[i].direct;
        const bool direct = std::any_of(speakers.begin(), speakers.end(), [](const auto& s) { return s.second; });
        if (!state.role.empty()) speakers[""] = direct;
        for (const auto& [who, named] : speakers) {
            if (state.away.erase(who)) continue;
            auto it = state.partners.find(who);
            if (it == state.partners.end() || named) {
                if (!replied) continue;
                state.partners[who] = {now_() + limits.window, limits.rounds};
            } else {
                --it->second.left;
                if (replied) it->second.expires = now_() + limits.window;
            }
        }
    }
    bool arm(const Key& key, Clock::time_point at) {
        if (schedule_(at, [this, key] { flush(key); })) return true;
        states_.erase(key);
        DICE_LOG_WARN_M("AI 对话", "群 {} 的 AI 任务队列已满或正在关闭，本轮结束。", key[2]);
        return false;
    }
    void flush(const Key& key) {
        std::vector<Message> messages;
        std::shared_ptr<Task> task;
        bool canWait;
        {
            std::lock_guard lock(mutex_);
            auto& s = states_.at(key);
            auto time = now_();
            auto start = s.lines.front().at;
            if (time - start > std::chrono::seconds(90)) { s.lines.clear(); s.waited = false; s.updates.reset(); prune(); return; }
            auto due = std::min(s.lines.back().at + quiet, start + std::chrono::seconds(5));
            if (due > time && s.lines.size() < 8) { arm(key, due); return; }
            for (auto& e : s.lines) { messages.push_back(e.message); if (messages.size() == 8) break; }
            task = s.lines.front().task;
            canWait = !s.waited && messages.size() < 8 && time - start < std::chrono::seconds(12);
        }
        auto newer = [&] {
            std::lock_guard lock(mutex_);
            return canWait && states_.at(key).lines.size() > messages.size();
        };
        TurnAction action = TurnAction::Skip;
        try { action = (*task)(messages, canWait, newer); }
        catch (...) { DICE_LOG_EXCEPTION("AI conversation turn"); }
        std::lock_guard lock(mutex_);
        auto& s = states_.at(key);
        if (canWait && (action == TurnAction::Wait || action == TurnAction::Recheck)) {
            s.waited = true;
            auto delay = s.lines.size() > messages.size() ? quiet : std::chrono::milliseconds(6000);
            arm(key, now_() + delay);
            return;
        }
        // An unrecognized voice trigger or newly disabled sender does not consume
        // independent messages already waiting behind it.
        auto consumed = action == TurnAction::DropFirst ? 1 : messages.size();
        if (action != TurnAction::DropFirst) settle(s, consumed, action == TurnAction::Reply);
        s.lines.erase(s.lines.begin(), s.lines.begin() + consumed);
        s.waited = false;
        if (!s.lines.empty()) arm(key, now_() + quiet);
        else { s.updates.reset(); prune(); }
    }

    uint64_t sequence_ = 0;
    std::mutex mutex_;
    std::map<Key, State> states_;
    Schedule schedule_;
    std::function<Clock::time_point()> now_;
    std::function<FollowLimits()> limits_;
};
} // namespace dice::aichat
