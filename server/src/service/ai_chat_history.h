#pragma once
#include "ai_chat.h"
#include "chat_history.h"
#include "../storage/database.h"
#include "../adapter/adapter_interface.h"

#include <ctime>
#include <set>

namespace dice::aichat {

// 读取本群到这一刻为止的聊天记录，包含骰娘自己刚发出的话。
// @p turn 本轮收到的发言（原文与识图结果，turn 编号从 1 起，与 @p batch 一一对应；
// turn 为 0 的一项不使用）。它们留在记录中原来的位置；记录里找不到的补在最后。
// @p seenBefore 首条发言到达前的最后一行，用来认出没有平台消息编号的发言。
template<class Store, class IsCommand>
History loadTurnHistory(ConfigManager& cfg, Store* cst, const std::vector<Message>& batch, const History& turn,
                        int limit, int64_t seenBefore, IsCommand isCommand) {
    History lines;
    if (batch.empty()) return lines;
    const auto& msg = batch.front();
    std::set<size_t> placed;
    std::map<std::string, std::string> names;

    std::vector<ChatMsgRow> rows;
    namespace orm = sqlite_orm;
    const auto inRoom = orm::c(&ChatMsgRow::platform) == msg.platform
        and orm::c(&ChatMsgRow::groupId) == msg.targetId
        and orm::c(&ChatMsgRow::recalled) == 0;
    if (cst && limit > 0) {
        try {
            rows = cst->template get_all<ChatMsgRow>(
                orm::where(inRoom and (orm::c(&ChatMsgRow::adapterId) == msg.adapterId or orm::c(&ChatMsgRow::adapterId) == std::string())),
                orm::order_by(&ChatMsgRow::id).desc(), orm::limit(limit + static_cast<int>(batch.size())));
            std::reverse(rows.begin(), rows.end());
        } catch (...) { DICE_LOG_EXCEPTION("AI chat context database read"); }
    }
    for (const auto& row : rows) if (!row.self && !row.userId.empty()) names[row.userId] = truncateChars(row.sender, 48);
    for (size_t i = 0; i < batch.size() && i < turn.size(); ++i) names.emplace(batch[i].senderId, truncateChars(turn[i].sender, 48));

    // 不同的人用了同一个名字时，补上账号尾号区分。
    std::map<std::string, std::string> owner;
    std::set<std::string> shared;
    for (const auto& [id, name] : names) if (!owner.emplace(name, id).second) shared.insert(name);
    if (!shared.empty()) for (auto& [id, name] : names)
        if (shared.contains(name)) name += "#" + (id.size() > 4 ? id.substr(id.size() - 4) : id);
    const auto nameOf = [&](const std::string& id, const std::string& fallback) {
        const auto known = names.find(id);
        return known == names.end() ? truncateChars(fallback, 48) : known->second;
    };
    const auto observed = [&](const std::string& adapter, const std::string& id) {
        return adapter == msg.adapterId ? recentImages().find({msg.platform, msg.adapterId, msg.targetId, id}) : std::string();
    };
    const auto wording = [&](const std::string& raw) { return cleanForAi(cfg, nameMentions(raw, names, msg.selfId)); };
    const auto excerpt = [&](const ChatMsgRow& row, int length) {
        auto text = wording(row.content);
        auto cite = (row.self ? std::string("你") : nameOf(row.userId, row.sender)) + "：" + truncateChars(text, length);
        if (truncateChars(text, length).size() < text.size()) cite += "…";
        if (auto image = observed(row.adapterId, row.msgId); !image.empty()) cite += "（图片识别结果，可能有误：" + image + "）";
        return cite;
    };
    const auto cited = [&](HistoryLine& line, const std::string& id, bool current) {
        if (id.empty()) return;
        for (const auto& row : rows)
            if (row.msgId == id && (row.adapterId == msg.adapterId || row.adapterId.empty())) { line.cite = excerpt(row, current ? 600 : 40); return; }
        if (!current) return;
        if (cst && limit > 0) try {
            const auto older = cst->template get_all<ChatMsgRow>(
                orm::where(inRoom and orm::c(&ChatMsgRow::msgId) == id and orm::c(&ChatMsgRow::adapterId) == msg.adapterId),
                orm::order_by(&ChatMsgRow::id).desc(), orm::limit(1));
            if (!older.empty()) { line.cite = excerpt(older.front(), 600); return; }
        } catch (...) { DICE_LOG_EXCEPTION("AI chat quote database read"); }
        line.citeMissing = true;
    };
    const auto current = [&](size_t i, int64_t time) {
        auto line = turn[i];
        line.text = wording(line.text);
        line.sender = nameOf(batch[i].senderId, line.sender);
        line.speakerId = batch[i].senderId;
        line.messageId = batch[i].id;
        line.time = time;
        cited(line, quotedId(batch[i]), true);
        lines.push_back(std::move(line));
        placed.insert(i);
    };

    int pending = 0, since = 0;   // 指令之后紧接着的本账号消息是执行结果，不是它说的话
    for (const auto& row : rows) {
        size_t match = batch.size();
        for (size_t i = 0; i < batch.size() && i < turn.size() && !row.self; ++i) {
            if (placed.contains(i)) continue;
            if (batch[i].id.empty() ? row.msgId.empty() && row.id > seenBefore && row.userId == batch[i].senderId
                                    : row.msgId == batch[i].id && row.adapterId == batch[i].adapterId) { match = i; break; }
        }
        if (match < batch.size()) {
            placed.insert(match);
            if (turn[match].turn) current(match, row.time);
            continue;
        }
        HistoryLine line;
        line.sender = nameOf(row.userId, row.sender);
        line.text = wording(row.content);
        line.self = row.self != 0;
        line.speakerId = row.userId;
        line.messageId = row.msgId;
        line.time = row.time;
        line.image = truncateChars(observed(row.adapterId, row.msgId), 160);
        if (line.self) {
            if (pending > 0) { line.command = true; --pending; }
        } else {
            const std::string self = "@你 ";
            if (isCommand(line.text.rfind(self, 0) == 0 ? line.text.substr(self.size()) : line.text)) { ++pending; since = 0; }
            else if (pending > 0 && ++since > 3) pending = 0;
            cited(line, chat_history::replyId(row.content), false);
        }
        if (!line.text.empty()) lines.push_back(std::move(line));
    }
    for (size_t i = 0; i < batch.size() && i < turn.size(); ++i)
        if (!placed.contains(i) && turn[i].turn) current(i, static_cast<int64_t>(std::time(nullptr)));
    return lines;
}

} // namespace dice::aichat
