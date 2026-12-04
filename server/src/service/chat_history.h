#pragma once

#include "../message/cq_code.h"
#include "../storage/database.h"
#include "group_chat_buffer.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>

namespace dice::chat_history {

inline nlohmann::json toMessage(const ChatMsgRow& row) {
    return {{"id", row.id}, {"sender", row.sender}, {"userId", row.userId},
            {"content", row.content}, {"self", row.self != 0}, {"time", row.time},
            {"recalled", row.recalled != 0}, {"msgId", row.msgId}, {"adapterId", row.adapterId}};
}

inline std::string replyId(const std::string& text) {
    for (size_t at = text.find("[CQ:reply,"); at != std::string::npos;
         at = text.find("[CQ:reply,", at + 10)) {
        const auto end = text.find(']', at);
        if (end == std::string::npos) break;
        const auto code = CQCode::fromString(text.substr(at, end - at + 1));
        const auto id = code.params.find("id");
        if (code.type == CQType::REPLY && id != code.params.end() && !id->second.empty())
            return id->second;
    }
    return {};
}

inline std::string messageSignature(const nlohmann::json& msg) {
    const auto id = msg.value("msgId", std::string());
    const auto account = msg.value("adapterId", std::string());
    if (!id.empty()) return nlohmann::json::array({account, id}).dump();
    return nlohmann::json::array({account, msg.at("time"), msg.at("userId"),
                                msg.at("self"), msg.at("content")})
        .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

inline void appendLive(nlohmann::json& messages, const nlohmann::json& live) {
    std::map<std::string, size_t> saved;
    for (const auto& msg : messages) ++saved[messageSignature(msg)];
    for (auto msg : live) {
        auto duplicate = saved.find(messageSignature(msg));
        if (duplicate != saved.end() && duplicate->second > 0) {
            --duplicate->second;
            continue;
        }
        msg["transient"] = true;
        messages.push_back(std::move(msg));
    }
    std::stable_sort(messages.begin(), messages.end(), [](const auto& a, const auto& b) {
        return a.value("time", int64_t{0}) < b.value("time", int64_t{0});
    });
    if (messages.size() > 100) messages.erase(messages.begin(), messages.end() - 100);
}

inline nlohmann::json read(Database& db, const std::string& platform,
                          const std::string& room, const std::string& account,
                          const std::string& around, bool includeQuotes) {
    using nlohmann::json;
    auto messages = json::array();
    auto quotes = json::object();
    const auto live = GroupChatLog::instance().recent(platform + ":" + room, 100, account);
    const auto liveHasAnchor = [&] {
        return std::any_of(live.begin(), live.end(), [&](const json& msg) {
            return msg.value("msgId", std::string()) == around;
        });
    };
    if (auto* store = db.getChatStorage()) {
        const auto inScope = orm::c(&ChatMsgRow::platform) == platform &&
            orm::c(&ChatMsgRow::groupId) == room &&
            (orm::is_equal(account, std::string()) || orm::c(&ChatMsgRow::adapterId) == account ||
             orm::c(&ChatMsgRow::adapterId) == std::string());
        const auto newest = orm::order_by(&ChatMsgRow::id).desc();
        std::vector<ChatMsgRow> rows;
        if (around.empty()) {
            rows = store->get_all<ChatMsgRow>(orm::where(inScope), newest, orm::limit(100));
            std::reverse(rows.begin(), rows.end());
        } else {
            const auto anchors = store->get_all<ChatMsgRow>(
                orm::where(inScope && orm::c(&ChatMsgRow::msgId) == around), newest);
            auto anchor = std::find_if(anchors.begin(), anchors.end(), [&](const ChatMsgRow& row) {
                return row.adapterId == account;
            });
            if (anchor == anchors.end()) anchor = anchors.begin();
            if (anchor != anchors.end()) {
                rows = store->get_all<ChatMsgRow>(
                    orm::where(inScope && orm::c(&ChatMsgRow::id) <= anchor->id), newest, orm::limit(26));
                std::reverse(rows.begin(), rows.end());
                auto after = store->get_all<ChatMsgRow>(
                    orm::where(inScope && orm::c(&ChatMsgRow::id) > anchor->id),
                    orm::order_by(&ChatMsgRow::id).asc(), orm::limit(25));
                rows.insert(rows.end(), std::make_move_iterator(after.begin()), std::make_move_iterator(after.end()));
            }
        }
        for (const auto& row : rows) messages.push_back(toMessage(row));
        if (around.empty() || (messages.empty() && liveHasAnchor())) appendLive(messages, live);
        if (includeQuotes) {
            std::set<std::string> loaded;
            for (const auto& msg : messages) loaded.insert(msg.value("msgId", std::string()));
            std::set<std::string> missing;
            for (const auto& msg : messages) {
                if (msg.value("recalled", false)) continue;
                auto id = replyId(msg.value("content", std::string()));
                if (!id.empty() && !loaded.contains(id)) missing.insert(std::move(id));
            }
            if (!missing.empty()) {
                const std::vector<std::string> ids(missing.begin(), missing.end());
                for (const auto& row : store->get_all<ChatMsgRow>(
                         orm::where(inScope && orm::in(&ChatMsgRow::msgId, ids)), newest)) {
                    if (!quotes.contains(row.msgId) ||
                        (row.adapterId == account && quotes[row.msgId].value("adapterId", "") != account)) {
                        quotes[row.msgId] = toMessage(row);
                    }
                }
            }
        }
    } else if (around.empty() || liveHasAnchor()) appendLive(messages, live);
    if (!includeQuotes) return messages;
    return {{"messages", std::move(messages)}, {"quotes", std::move(quotes)}};
}

}  // namespace dice::chat_history
