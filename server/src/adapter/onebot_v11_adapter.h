#pragma once
#include "group_notice_semantics.h"
#include "outbound_logging.h"
#include "onebot_account_identity.h"
#include "onebot_member_snapshot.h"
#include "onebot_member_roles.h"
#include "onebot_login_wait.h"

#include "../core/identity/identity_binding.h"
// ─── Dice!Next v3.0.0 — OneBot v11 Adapter ───────────────────
// Implements the OneBot v11 protocol over WebSocket.
//
// Supports:
//   - Forward WS: Dice!Next connects to OneBot client (NapCat/LLOneBot/Lagrange)
//   - Reverse WS: OneBot client connects to Dice!Next (TODO)
//
// OneBot v11 Protocol Reference:
//   https://github.com/botuniverse/onebot-11

#include "adapter_interface.h"
#include "../common/logger.h"
#include "../common/markdown.h"
#include "../service/image_send.h"   // 发送期图片码解析
#include "self_echo_filter.h"        // 跨骰防环护栏 + 回声文字归一化
#include "outgoing_tracker.h"         // 出站确认 + 本号副本识别
#include "../common/traffic_ring.h"    // 诊断包：最近的原始收发

#include <drogon/WebSocketClient.h>
#include <drogon/HttpAppFramework.h>  // for drogon::app()
#include <drogon/utils/Utilities.h>   // for base64Encode (group-file upload)
#include <trantor/net/EventLoop.h>
#include <trantor/net/TcpServer.h>
#include <trantor/net/InetAddress.h>

#include <atomic>
#include <charconv>
#include <queue>
#include <set>
#include <mutex>
#include <sstream>
#include <algorithm>
#include <future>
#include <chrono>

namespace dice {

class OneBotV11Adapter : public IAdapter,
                         public std::enable_shared_from_this<OneBotV11Adapter> {
public:
    OneBotV11Adapter(const std::string& adapterId)
        : IAdapter(adapterId), id_(adapterId)
    {}

    // ─── IAdapter Interface ──────────────────────────────────

    std::string id() const override { return id_; }
    std::string platform() const override { return "onebot_v11"; }
    std::string version() const override { return "1.0.0"; }

    json capabilities() const override {
        return {
            {"friends", true}, {"friend_delete", true}, {"kick", true}, {"ban", true}, {"poke", true},
            {"forward", true}, {"group_file", true}, {"group_card", true},
            {"member_list", true}, {"group_leave", true},
        };
    }

    bool configure(const json& config) override {
        setDisplayName(config.value("name", id_));
        endpoint_ = config.value("endpoint", "ws://localhost:6700");
        // Strip a trailing slash so newWebSocketClient gets a clean scheme://host:port.
        while (!endpoint_.empty() && endpoint_.back() == '/') endpoint_.pop_back();
        accessToken_ = config.value("accessToken", "");
        if (config.contains("connectionMode"))
            mode_ = config["connectionMode"].get<std::string>();
        // 内置登录用：反向 WS 只听 127.0.0.1，并且握手必须带对令牌。
        // 普通反向 WS 账号不设这两项，行为不变。
        loopbackOnly_ = config.value("listenLoopback", false);
        requireToken_ = config.value("requireToken", false);
        // 正向 WS 的路径。多数协议端在根路径上，openopq 在 /onebot/v11/ws。
        wsPath_ = config.value("wsPath", std::string("/"));
        if (wsPath_.empty() || wsPath_.front() != '/') wsPath_ = "/" + wsPath_;
        // 协议端由 DN 自己在本机拉起（内置登录）：它重启、还没扫码都是常态，
        // 重连不该退避到一分钟一次、更不该二十次后暂停；登录资料也要等扫完码再取。
        managedPeer_ = config.value("managedPeer", false);
        setMessageFormatOverride(parseFormatOverride(config.value("message_format", std::string())));
        DICE_LOG_INFO("OneBotV11「{}」配置已读取：端点 {}，连接模式 {}。", this->name(), endpoint_, mode_);
        return true;
    }

    bool start() override {
        if (connected_) return true;
        stopping_ = false;

        // ── Forward WS: Dice connects to OneBot server ──────────
        if (mode_ == "forward_ws") {
            return startForwardWs();
        }

        // ── Reverse WS: OneBot client connects to Dice ──────────
        if (mode_ == "reverse_ws") {
            return startReverseWs();
        }

        lastError_ = "connection mode '" + mode_ + "' not implemented yet (use forward_ws or reverse_ws)";
        DICE_LOG_ERROR("OneBotV11 '{}': {}", this->name(), lastError_);
        return false;
    }

    void stop() override {
        {
            std::lock_guard lock(groupLeaveMutex_);
            stopping_ = true;
            ++groupLeaveGeneration_;
            nextGroupLeaveAt_ = {};
        }
        if (tcpServer_) { tcpServer_->stop(); tcpServer_.reset(); }
        if (revLoop_) { revLoop_->getLoop()->quit(); revLoop_.reset(); }
        if (wsClient_) { wsClient_->stop(); wsClient_.reset(); }
        connected_ = false;
        peerOnline_ = false;
        DICE_LOG_INFO("OneBotV11「{}」已停止。", this->name());
    }

    // 托管的协议端（内置登录）：WS 连上只说明进程在，QQ 扫码登录、在线才算连上。
    bool isConnected() const override { return connected_ && (!managedPeer_ || peerOnline_); }
    std::string lastError() const override { return lastError_; }

    /// fine-grained link state. "connected" / "timeout"（重连20次失败已暂停）/ "disconnected".
    /// "timeout" 用来和「已禁用」区分开：适配器仍是 enabled，只是暂停自动重连，可手动重连。
    std::string connectionStatus() const override {
        if (connected_ && managedPeer_ && !peerOnline_) return peerStarting_ ? "connecting" : "disconnected";
        if (connected_) return "connected";
        if (timedOut_)  return "timeout";
        return "disconnected";
    }

    /// 手动重连——清零退避计数与超时标记，重新开始连接。
    /// （自动重连走 scheduleReconnect 不清零，否则退避失效；只有手动 resume 才清零。）
    void resumeConnection() override {
        reconnectAttempts_ = 0;
        timedOut_ = false;
        lastError_.clear();
        if (!connected_) start();
    }

    // ─── Send Messages ───────────────────────────────────────

    // 跨骰：出站预处理——跨骰护栏（开头是指令→插零宽空格）。本号副本由
    // sendOneBotAction 提交时登记到 tracker_，按平台确认识别。
    std::string prepOutgoing(const std::string& /*target*/, const std::string& text,
                             ContentFormat format = ContentFormat::kPlainText) {
        // Never guess from user text. Only explicitly-marked Markdown is
        // downgraded; legacy plugin/custom text remains byte-for-byte literal.
        return guardCrossBot(format == ContentFormat::kMarkdown ? markdown::toPlainText(text) : text);
    }

    void sendMessage(const Message& msg) override {
        json payload;
        std::string action;

        // Use OneBot array message format; parse any embedded image/at/CQ codes.
        json messageArray = buildSegments(prepOutgoing(msg.targetId, msg.content));

        switch (msg.type) {
        case MessageType::kPrivate:
            payload = {{"user_id", parseId(msg.targetId)}, {"message", messageArray}};
            action = "send_private_msg";
            break;
        case MessageType::kGroup:
            payload = {{"group_id", parseId(msg.targetId)}, {"message", messageArray}};
            action = "send_group_msg";
            break;
        case MessageType::kChannel:
            payload = {{"guild_id", msg.extra.value("guild_id", msg.targetId)},
                       {"channel_id", msg.targetId},
                       {"message", messageArray}};
            action = "send_guild_channel_msg";
            break;
        }

        sendOneBotAction(action, payload);
    }

    bool supportsMessageReply() const override { return true; }
    void sendReply(const Message& original, const std::string& replyText) override {
        sendReplyFormatted(original, replyText, ContentFormat::kPlainText);
    }
    void sendReplyFormatted(const Message& original, const std::string& replyText,
                            ContentFormat format) override {
        submitReply(original, replyText, format);
    }

    // Panel sends wait for the platform's confirmation and its message ID. When
    // it is slow, the callback first reports pending = true, then once more with
    // the outcome (sent, refused, or still unconfirmed after two minutes).
    struct PanelSendResult {
        std::string messageId;
        std::string error;
        bool pending = false;
        bool unconfirmed = false;
    };
    using PanelSendCallback = std::function<void(const PanelSendResult&)>;
    void sendPanelMessage(Message original, std::string text, PanelSendCallback done) {
        if (original.id.empty()) {
            submitPanelMessage(original, text, false, std::move(done));
            return;
        }
        json id = original.id;
        int64_t number = 0;
        const auto* end = original.id.data() + original.id.size();
        const auto parsed = std::from_chars(original.id.data(), end, number);
        if (parsed.ec == std::errc{} && parsed.ptr == end) id = number;
        const auto weak = weak_from_this();
        requestPanelAction("get_msg", {{"message_id", std::move(id)}},
            [weak, original = std::move(original), text = std::move(text),
             done = std::move(done)](const json& data, bool accepted) mutable {
                auto self = weak.lock();
                if (!self || self->stopping_ || !self->isConnected()) {
                    done({{}, "OneBot is disconnected"});
                } else if (!accepted || !data.is_object() || !data.contains("message") ||
                           !matchesReplyTarget(original, data)) {
                    done({{}, "OneBot could not resolve the original message in this conversation"});
                } else {
                    self->submitPanelMessage(original, text, data["message"].is_string(), std::move(done));
                }
            });
    }

private:
    using PanelActionCallback = std::function<void(const json&, bool)>;

    // A reply that never arrives resolves with {"__panel_timeout": true}.
    void requestPanelAction(const std::string& action, const json& params, PanelActionCallback finish,
                            double timeoutSeconds = 5.0) {
        const auto echo = "panel-chat:" + std::to_string(++echoSeq_);
        {
            std::lock_guard lock(panelReplyMutex_);
            pendingPanelReplies_.emplace(echo, std::move(finish));
        }
        try {
            if (!sendOneBotAction(action, params, echo)) {
                resolvePanelReply(echo, nullptr, false);
                return;
            }
        } catch (...) {
            resolvePanelReply(echo, nullptr, false);
            return;
        }
        drogon::app().getLoop()->runAfter(timeoutSeconds, [weak = weak_from_this(), echo] {
            if (auto self = weak.lock()) self->resolvePanelReply(echo, json{{"__panel_timeout", true}}, false);
        });
    }

    void submitPanelMessage(const Message& original, const std::string& text,
                            bool useCq, PanelSendCallback done) {
        json params;
        try {
            auto segments = replySegments(original, text, ContentFormat::kPlainText);
            if (managedPeer_) imgsend::rewriteLocalImagesToBase64(segments);
            params = useCq ? json{{"message", serializeCQ(segments)}, {"auto_escape", false}}
                           : json{{"message", std::move(segments)}};
            const bool group = original.type == MessageType::kGroup;
            params[group ? "group_id" : "user_id"] = parseId(original.targetId);
        } catch (const std::exception& error) {
            done({{}, error.what()});
            return;
        }
        // Answer the panel before its own request timeout (15 s for text, 60 s
        // with images): a managed openopq signs and uploads before the platform
        // acknowledges. Past that the panel shows "confirming" and asks again;
        // the tracker still takes the late answer or the platform's copy.
        const auto dumped = params.dump();
        const bool withImage = dumped.find("\"image\"") != std::string::npos ||
                               dumped.find("[CQ:image") != std::string::npos;
        struct Wait { std::mutex mutex; bool answered = false; PanelSendCallback done; };
        auto wait = std::make_shared<Wait>();
        wait->done = std::move(done);
        auto notify = [wait](OutgoingTracker::Outcome outcome, const std::string& id, const std::string& error) {
            PanelSendResult result;
            result.messageId = id;
            if (outcome == OutgoingTracker::Outcome::kFailed) result.error = error.empty() ? "平台拒绝发送" : error;
            if (outcome == OutgoingTracker::Outcome::kUnconfirmed) {
                result.unconfirmed = true;
                result.error = "平台两分钟内没有确认这条消息，无法确定是否已送达";
            }
            { std::lock_guard lock(wait->mutex); wait->answered = true; }
            wait->done(result);
        };
        const auto action = original.type == MessageType::kGroup ? "send_group_msg" : "send_private_msg";
        bool submitted = false;
        try { submitted = sendOneBotAction(action, params, "", std::move(notify)); }
        catch (const std::exception& error) { wait->done({{}, error.what()}); return; }
        if (!submitted) { wait->done({{}, "OneBot is disconnected"}); return; }
        drogon::app().getLoop()->runAfter(withImage ? 50.0 : 12.0, [wait] {
            {
                std::lock_guard lock(wait->mutex);
                if (wait->answered) return;
            }
            PanelSendResult result;
            result.pending = true;
            wait->done(result);
        });
    }

    static bool matchesReplyTarget(const Message& original, const json& data) {
        const auto type = jsonField(data, "message_type");
        const auto id = jsonField(data, "message_id");
        if (!id.empty() && id != original.id) return false;
        if (original.type == MessageType::kGroup) {
            const auto group = jsonField(data, "group_id");
            return (type.empty() || type == "group") &&
                   (group.empty() || group == original.targetId);
        }
        const auto user = jsonField(data, "user_id");
        const auto peer = jsonField(data, "target_id");
        return (type.empty() || type == "private") &&
               (user.empty() || user == original.targetId ||
                (user == original.selfId && (peer.empty() || peer == original.targetId)));
    }

    void resolvePanelReply(const std::string& echo, const json& data, bool accepted) {
        PanelActionCallback finish;
        {
            std::lock_guard lock(panelReplyMutex_);
            auto request = pendingPanelReplies_.extract(echo);
            if (request.empty()) return;
            finish = std::move(request.mapped());
        }
        finish(data, accepted);
    }

    json replySegments(const Message& original, const std::string& replyText, ContentFormat format) {
        auto segments = buildSegments(prepOutgoing(original.targetId, replyText, format));
        if (!original.id.empty()) {
            segments.insert(segments.begin(), json{{"type", "reply"}, {"data", {{"id", original.id}}}});
        }
        return segments;
    }

    bool submitReply(const Message& original, const std::string& replyText, ContentFormat format) {
        json params = {{"message", replySegments(original, replyText, format)}};
        switch (original.type) {
        case MessageType::kPrivate:
            params["user_id"] = parseId(original.targetId);
            return sendOneBotAction("send_private_msg", params);
        case MessageType::kChannel:
            params["guild_id"] = original.extra.value("guild_id", original.targetId);
            params["channel_id"] = original.targetId;
            return sendOneBotAction("send_guild_channel_msg", params);
        case MessageType::kGroup:
        default:
            params["group_id"] = parseId(original.targetId);
            return sendOneBotAction("send_group_msg", params);
        }
    }

public:
    // ─── Event Handlers ──────────────────────────────────────

    void onMessage(MessageCallback cb) override {
        messageCallbacks_.push_back(std::move(cb));
    }

    void onEvent(EventCallback cb) override {
        eventCallbacks_.push_back(std::move(cb));
    }

    void onOutgoing(MessageCallback cb) override {
        std::lock_guard lock(outgoingCallbackMutex_);
        outgoingCallbacks_.push_back(std::move(cb));
    }
    bool recordsOutgoing() const override { return true; }

    void setFriendRequest(const std::string& flag, bool approve,
                          const std::string& remark = "") override {
        sendOneBotAction("set_friend_add_request",
            {{"flag", flag}, {"approve", approve}, {"remark", remark}});
    }
    void setGroupRequest(const std::string& flag, const std::string& subType,
                         bool approve, const std::string& reason = "") override {
        sendOneBotAction("set_group_add_request",
            {{"flag", flag}, {"sub_type", subType}, {"approve", approve}, {"reason", reason}});
    }

    // ─── Platform Operations ─────────────────────────────────

    std::string getLoginId() const override { return identity_.id(); }
    std::string getLoginName() const override { return identity_.name(); }

    std::string getGroupName(const std::string& groupId) const override {
        std::lock_guard<std::mutex> lock(dataMutex_);
        return groupNames_.count(groupId) ? groupNames_.at(groupId) : groupId;
    }

    std::vector<std::string> getGroupMemberList(const std::string& groupId) const override {
        std::lock_guard<std::mutex> lock(dataMutex_);
        const auto group = memberSnapshots_.find(groupId);
        return group == memberSnapshots_.end() ? std::vector<std::string>() : group->second.ids;
    }
    std::string getUserName(const std::string& userId, const std::string& groupId = {}) const override {
        std::lock_guard<std::mutex> lock(dataMutex_);
        const auto group = memberSnapshots_.find(groupId);
        if (group != memberSnapshots_.end()) {
            const auto user = group->second.names.find(userId);
            if (user != group->second.names.end()) return user->second;
        }
        const auto friendName = friendNames_.find(userId);
        return friendName == friendNames_.end() ? std::string() : friendName->second;
    }
    bool isGroupAdmin(const std::string& groupId, const std::string& userId) const override {
        const std::string role = memberRole(groupId, userId);
        return role == "admin" || role == "owner";
    }
    bool isGroupOwner(const std::string& groupId, const std::string& userId) const override {
        return memberRole(groupId, userId) == "owner";
    }
    /// Ask the platform for ONE member's role when the message did not carry
    /// `sender.role`.  Rate-limited per group+user so permission checks on
    /// every command cannot spam the QQ client.
    void refreshMemberRole(const std::string& groupId, const std::string& userId) override {
        if (groupId.empty() || userId.empty()) return;
        {
            std::lock_guard<std::mutex> lk(dataMutex_);
            const auto now = std::chrono::steady_clock::now();
            const std::string key = groupId + "\x1f" + userId;
            auto it = roleRefreshAt_.find(key);
            if (it != roleRefreshAt_.end() && now - it->second < kRoleRefreshInterval) return;
            roleRefreshAt_[key] = now;
        }
        sendOneBotAction("get_group_member_info",
            {{"group_id", parseId(groupId)}, {"user_id", parseId(userId)}},
            "role:" + groupId + ":" + userId);
    }
    bool canQueryMemberRole(const std::string& groupId, const std::string& userId) const override {
        if (groupId.empty() || userId.empty() || !isConnected()) return false;
        std::lock_guard<std::mutex> lk(dataMutex_);
        const auto it = roleRefreshAt_.find(groupId + "\x1f" + userId);
        return it == roleRefreshAt_.end() || std::chrono::steady_clock::now() - it->second >= kRoleRefreshInterval;
    }
    void observeMemberRole(const std::string& groupId, const std::string& userId, const std::string& role) override {
        std::lock_guard<std::mutex> lk(dataMutex_);
        roleCache_.put(groupId, userId, role);
    }
    void setGroupKick(const std::string& groupId, const std::string& userId) override {
        DICE_LOG_INFO("OneBotV11「{}」请求移出群 {} 的成员 {}，等待平台结果。", this->name(), groupId, userId);
        sendOneBotAction("set_group_kick", {{"group_id", parseId(groupId)}, {"user_id", parseId(userId)}});
    }
    void setGroupBan(const std::string& groupId, const std::string& userId, int durationSec) override {
        DICE_LOG_INFO("OneBotV11 '{}': set_group_ban group={} user={} duration={}s{}",
                      this->name(), groupId, userId, durationSec, durationSec == 0 ? " (解禁)" : "");
        sendOneBotAction("set_group_ban", {{"group_id", parseId(groupId)}, {"user_id", parseId(userId)}, {"duration", durationSec}});
    }
    void setGroupSpecialTitle(const std::string& groupId, const std::string& userId,
                              const std::string& title) override {
        sendOneBotAction("set_group_special_title", {{"group_id", parseId(groupId)},
            {"user_id", parseId(userId)}, {"special_title", title}});
    }

    // ─── Joined-group / member caches (web group-management) ──
    void refreshGroupList() override {
        // Cached/configured identity is not proof that the protocol has logged in.
        if (managedPeer_ && !peerOnline_) return;
        sendOneBotAction("get_group_list", json::object(), "glist");
        sendOneBotAction("get_friend_list", json::object(), "flist");   // 好友数量
    }
    // 主动反查群名。snowluma 等协议端 get_group_list 不带 group_name 时，
    // 逐群 get_group_info 补齐。**非阻塞**——结果经 "ginfo:<gid>" echo 回流缓存；
    // 不能在 WS 接收线程同步等 invokeAction（事件回调就跑在该线程，会自锁 8s）。
    // ginfoInflight_ 去重，避免重复请求。
    void requestGroupInfo(const std::string& gid) {
        if (gid.empty() || !connected_) return;
        {
            std::lock_guard<std::mutex> lk(dataMutex_);
            if (!ginfoInflight_.insert(gid).second) return;   // 已在查
        }
        sendOneBotAction("get_group_info", {{"group_id", parseId(gid)}, {"no_cache", false}}, "ginfo:" + gid);
    }
    std::vector<std::pair<std::string, std::string>> getGroupList() const override {
        std::lock_guard<std::mutex> lk(dataMutex_);
        std::vector<std::pair<std::string, std::string>> v;
        for (auto& [k, n] : groupList_) v.push_back({k, n});
        return v;
    }
    int getFriendCount() const override { std::lock_guard<std::mutex> lk(dataMutex_); return friendCount_; }
    std::vector<std::string> getFriendList() const override {
        std::lock_guard<std::mutex> lk(dataMutex_); return friendList_;
    }

    /// 删除好友（NapCat delete_friend）。
    void deleteFriend(const std::string& userId) override {
        sendOneBotAction("delete_friend", {{"user_id", parseId(userId)}});
        DICE_LOG_INFO("OneBotV11「{}」请求删除好友 {}，等待平台结果。", this->name(), userId);
    }

    /// 同步调用 OneBot API，等待 echo 响应（群文件列表/下载链等）。
    /// ⚠️ 不得在适配器接收线程调用（等待的响应正是该线程投递的 → 死锁）；
    /// WebUI 的 drogon 处理线程使用没问题。超时/未连接返回 null。
    json invokeAction(const std::string& action, const json& params, int timeoutMs = 8000) override {
        if (!connected_) return json();
        static std::atomic<long> s_invokeSeq{0};
        const std::string echo = "invoke:" + id_ + ":" + std::to_string(++s_invokeSeq);
        auto pr = std::make_shared<std::promise<json>>();
        {
            std::lock_guard<std::mutex> lk(invokeMutex_);
            pendingInvokes_[echo] = pr;
        }
        sendOneBotAction(action, params, echo);
        json out;
        auto fut = pr->get_future();
        if (fut.wait_for(std::chrono::milliseconds(timeoutMs)) == std::future_status::ready) {
            try { out = fut.get(); } catch (...) {}
        } else {
            DICE_LOG_WARN("OneBotV11「{}」接口「{}」等待 {} 毫秒后仍未取得响应。", this->name(), action, timeoutMs);
        }
        {
            std::lock_guard<std::mutex> lk(invokeMutex_);
            pendingInvokes_.erase(echo);
        }
        return out;
    }

    /// 戳一戳。优先 NapCat 扩展 API group_poke；老实现(go-cqhttp)走 [CQ:poke] 消息段。
    void sendGroupPoke(const std::string& groupId, const std::string& userId) override {
        sendOneBotAction("group_poke", {{"group_id", parseId(groupId)}, {"user_id", parseId(userId)}});
    }

    /// NapCat/go-cqhttp get_group_msg_history —— 结果经 kGroupHistory 事件回流。
    void requestGroupHistory(const std::string& groupId, int count) override {
        json p{{"group_id", parseId(groupId)}};
        if (count > 0) p["count"] = count;   // NapCat 支持 count；不支持的实现忽略该参数
        sendOneBotAction("get_group_msg_history", p, "history:" + groupId);
    }
    void refreshMembers(const std::string& groupId) override {
        sendOneBotAction("get_group_member_list", {{"group_id", parseId(groupId)}}, "members:" + groupId);
        const auto self = getLoginId();
        if (!self.empty())
            sendOneBotAction("get_group_member_info",
                {{"group_id", parseId(groupId)}, {"user_id", parseId(self)}},
                "role:" + groupId + ":" + self);
    }
    int getGroupMemberCount(const std::string& groupId) const override {
        std::lock_guard<std::mutex> lk(dataMutex_);
        auto it = groupCount_.find(groupId);
        return it != groupCount_.end() ? it->second : 0;
    }
    std::string getSelfRole(const std::string& groupId) const override {
        std::lock_guard<std::mutex> lk(dataMutex_);
        auto it = selfRole_.find(groupId);
        return it != selfRole_.end() ? it->second : "";
    }
    void refreshSelfRole(const std::string& groupId) override {
        const auto self = getLoginId();
        if (self.empty()) return;
        {
            // 协议端群列表可能残留已退出的群；查询失败后短期内不再重复请求。
            std::lock_guard<std::mutex> lk(dataMutex_);
            auto it = selfRoleMissingAt_.find(groupId);
            if (it != selfRoleMissingAt_.end()
                && std::chrono::steady_clock::now() - it->second < std::chrono::hours(6)) return;
        }
        sendOneBotAction("get_group_member_info",
            {{"group_id", parseId(groupId)}, {"user_id", parseId(self)}},
            "role:" + groupId + ":" + self);
    }
    json getMembers(const std::string& groupId) const override {
        std::lock_guard<std::mutex> lk(dataMutex_);
        auto it = memberLists_.find(groupId);
        return it != memberLists_.end() ? it->second : json::array();
    }

    void setGroupCard(const std::string& groupId, const std::string& userId,
                      const std::string& card) override {
        if (parseId(userId) == 0) {
            DICE_LOG_WARN("OneBotV11 '{}': set_group_card skipped — empty/invalid user_id (login not ready?)", this->name());
            return;
        }
        DICE_LOG_INFO("OneBotV11 '{}': set_group_card group={} user={} card='{}'", this->name(), groupId, userId, card);
        sendOneBotAction("set_group_card", {{"group_id", parseId(groupId)},
            {"user_id", parseId(userId)}, {"card", card}});
    }
    void setGroupName(const std::string& groupId, const std::string& name) override {
        DICE_LOG_INFO("OneBotV11 '{}': set_group_name group={} name='{}'", this->name(), groupId, name);
        sendOneBotAction("set_group_name", {{"group_id", parseId(groupId)}, {"group_name", name}});
    }
    void sendGroupMessage(const std::string& groupId, const std::string& text) override {
        sendGroupMessageFormatted(groupId, text, ContentFormat::kPlainText);
    }
    void sendGroupMessageFormatted(const std::string& groupId, const std::string& text,
                                   ContentFormat format) override {
        sendOneBotAction("send_group_msg", {{"group_id", parseId(groupId)}, {"message", buildSegments(prepOutgoing(groupId, text, format))}});
    }
    /// Send to a group as a STRING message so the platform parses CQ codes
    /// ([CQ:at,qq=..] / [CQ:image,..]). auto_escape=false keeps them as codes.
    void sendGroupMessageCQ(const std::string& groupId, const std::string& cqText) override {
        sendOneBotAction("send_group_msg",
            {{"group_id", parseId(groupId)}, {"message", normalizeCQText(prepOutgoing(groupId, cqText))}, {"auto_escape", false}});
    }
    void sendPrivateMessage(const std::string& userId, const std::string& text) override {
        sendPrivateMessageFormatted(userId, text, ContentFormat::kPlainText);
    }
    void sendPrivateMessageFormatted(const std::string& userId, const std::string& text,
                                     ContentFormat format) override {
        sendOneBotAction("send_private_msg", {{"user_id", parseId(userId)}, {"message", buildSegments(prepOutgoing(userId, text, format))}});
    }
    /// Send a 合并转发 (merged-forward / chat-record) message: each node is one bubble,
    /// attributed to the bot. Uses the OneBot `send_group_forward_msg` custom-node API.
    bool sendGroupForwardMsg(const std::string& groupId,
                             const std::vector<std::string>& nodes) override {
        return sendGroupForwardMsgFormatted(groupId, nodes, ContentFormat::kPlainText);
    }
    bool sendGroupForwardMsgFormatted(const std::string& groupId,
                                      const std::vector<std::string>& nodes,
                                      ContentFormat format) override {
        if (nodes.empty()) return false;
        std::string botName = getLoginName();
        if (botName.empty()) botName = "\xe9\xaa\xb0\xe5\xa8\x98"; // 骰娘
        std::string uin = getLoginId();
        if (uin.empty()) uin = "10000";
        json messages = json::array();
        for (const auto& n : nodes) {
            const std::string plain = prepOutgoing(groupId, n, format);
            messages.push_back({
                {"type", "node"},
                {"data", {{"name", botName}, {"uin", uin}, {"content", buildSegments(plain)}}}
            });
        }
        sendOneBotAction("send_group_forward_msg",
            {{"group_id", parseId(groupId)}, {"messages", messages}});
        return true;
    }
    void uploadGroupFile(const std::string& groupId, const std::string& name,
                         const std::string& content, const std::string& localPath = "") override {
        // Try the local path FIRST (cheap, no payload bloat — works when OneBot
        // shares our filesystem / runs on the same host). If that fails (remote /
        // containerized OneBot can't stat it → the ENOENT retcode=1200), the echo
        // handler resends the content as base64:// (no shared FS needed).
        if (!localPath.empty()) {
            std::string echo = "ufup:" + std::to_string(++echoSeq_);
            {
                std::lock_guard<std::mutex> lk(dataMutex_);
                pendingUploads_[echo] = PendingUpload{groupId, name, content};
            }
            sendOneBotAction("upload_group_file",
                {{"group_id", parseId(groupId)}, {"file", localPath}, {"name", name}}, echo);
            return;
        }
        // No local copy → go straight to base64.
        uploadGroupFileBase64(groupId, name, content);
    }

    /// Send a group file as base64:// (the cross-host path). Used as the fallback
    /// after a local-path attempt fails, or directly when no on-disk copy exists.
    void uploadGroupFileBase64(const std::string& groupId, const std::string& name,
                               const std::string& content) {
        if (content.empty()) return;
        std::string b64 = drogon::utils::base64Encode(
            reinterpret_cast<const unsigned char*>(content.data()), content.size());
        sendOneBotAction("upload_group_file",
            {{"group_id", parseId(groupId)}, {"file", "base64://" + b64}, {"name", name}},
            "ufupb");  // base64 attempt; failure here is logged by the generic handler
    }

    /// Leave the group, deferred ~1.5s so the .dismiss reply is delivered first.
    bool supportsGroupLeave() const override { return true; }
    void leaveGroup(const std::string& groupId) override {
        auto weak = weak_from_this();
        int64_t gid = parseId(groupId);
        if (gid <= 0) return;
        double delay;
        uint64_t generation;
        {
            std::lock_guard lock(groupLeaveMutex_);
            if (stopping_) return;
            generation = groupLeaveGeneration_;
            const auto now = std::chrono::steady_clock::now();
            const auto due = std::max(now + std::chrono::milliseconds(1500), nextGroupLeaveAt_);
            nextGroupLeaveAt_ = due + std::chrono::milliseconds(1500);
            delay = std::chrono::duration<double>(due - now).count();
        }
        drogon::app().getLoop()->runAfter(delay, [weak, gid, generation]() {
            auto self = weak.lock();
            if (!self) return;
            std::lock_guard lock(self->groupLeaveMutex_);
            if (self->stopping_ || generation != self->groupLeaveGeneration_) return;
            try {
                if (self->sendOneBotAction("set_group_leave", {{"group_id", gid}}, "leave:" + std::to_string(gid))) {
                    DICE_LOG_INFO("OneBotV11「{}」已提交群 {} 的退群请求，等待平台确认。", self->name(), gid);
                } else {
                    DICE_LOG_WARN("OneBotV11「{}」未能向平台提交群 {} 的退群请求，请检查连接。", self->name(), gid);
                }
            } catch (const std::exception& e) {
                DICE_LOG_WARN("OneBotV11「{}」提交群 {} 的退群请求时发生错误：{}", self->name(), gid, e.what());
            }
        });
    }

private:
    // ─── Forward WS: Dice connects to OneBot client ────────────
    bool startForwardWs() {
        wsClient_ = drogon::WebSocketClient::newWebSocketClient(endpoint_);
        if (!wsClient_) { lastError_ = "Failed to create WS client"; return false; }
        auto self = shared_from_this();
        wsClient_->setMessageHandler([self](std::string&& raw, const drogon::WebSocketClientPtr&, const drogon::WebSocketMessageType& type) {
            if (type == drogon::WebSocketMessageType::Text || type == drogon::WebSocketMessageType::Binary)
                self->onRawMessage(std::move(raw));
        });
        wsClient_->setConnectionClosedHandler([self](const drogon::WebSocketClientPtr&) {
            self->connected_ = false;
            self->peerOnline_ = false;
            DICE_LOG_WARN("OneBotV11「{}」连接已断开，将按重连策略处理。", self->name());
            self->scheduleReconnect();
        });
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setPath(wsPath_);
        if (!accessToken_.empty()) req->addHeader("Authorization", "Bearer " + accessToken_);
        if (!managedPeer_ || reconnectAttempts_ <= 1 || reconnectAttempts_ % 20 == 0)
            DICE_LOG_INFO("OneBotV11「{}」开始连接协议端 {}{}。", this->name(), endpoint_, wsPath_);
        wsClient_->connectToServer(req, [self](drogon::ReqResult r, const drogon::HttpResponsePtr&, const drogon::WebSocketClientPtr&) {
            if (r != drogon::ReqResult::Ok) { self->connected_=false; self->lastError_="WS connect failed"; self->scheduleReconnect(); }
            else { self->connected_=true; self->lastError_.clear(); self->timedOut_=false; self->synchronizePeer(); }
                    // after stable connection, reset reconnect counter
                    if (self->stabilityTimer_) self->stabilityTimer_.reset();
                    self->stabilityTimer_ = std::make_shared<trantor::TimerId>();
                    auto weak = std::weak_ptr<OneBotV11Adapter>(self);
                    *self->stabilityTimer_ = drogon::app().getLoop()->runAfter(kStableAfterSec, [weak]() {
                        if (auto s = weak.lock()) { s->reconnectAttempts_ = 0; s->stabilityTimer_.reset(); }
                    });
        });
        return true;
    }

    // ─── Reverse WS: OneBot client connects to Dice ───────────
    bool startReverseWs() {
        int port = 6700;
        try { port = std::stoi(endpoint_); } catch (...) { lastError_ = "Invalid port: " + endpoint_; return false; }
        // 已经在监听就别再建一次：重建 TcpServer 会让旧的那个在别的线程上析构，
        // trantor 直接中止进程（2026-10-17 BDC 托管开通时撞上过）。
        if (revLoop_ && tcpServer_) return true;
        auto self = shared_from_this();
        revLoop_ = std::make_shared<trantor::EventLoopThread>();
        revLoop_->run();
        tcpServer_ = std::make_shared<trantor::TcpServer>(revLoop_->getLoop(),
            trantor::InetAddress(static_cast<uint16_t>(port), loopbackOnly_), "revws-" + id_);
        tcpServer_->setRecvMessageCallback([self](const trantor::TcpConnectionPtr& conn, trantor::MsgBuffer* buf) {
            self->onRevWsData(conn, buf);
        });
        tcpServer_->setConnectionCallback([self](const trantor::TcpConnectionPtr& conn) {
            if (conn->connected()) {
                // Accept exactly ONE primary connection. Any extra connection — a
                // second OneBot client, or a stray HTTP/browser probe — is closed
                // immediately and never becomes the primary, so probing the port
                // cannot disturb the live OneBot link.
                // IMPORTANT: never call forceClose() while holding revConnMutex_ —
                // trantor may invoke the disconnect callback synchronously, which
                // re-locks the same (non-recursive) mutex → undefined behavior.
                bool reject = false;
                {
                    std::lock_guard lk(self->revConnMutex_);
                    if (self->revConn_) reject = true;
                    else { self->revConn_ = conn; self->revBuffer_.clear(); self->revFrag_.clear(); }
                }
                if (reject) {
                    DICE_LOG_WARN("OneBotV11「{}」反向 WS 已有客户端，拒绝额外连接。", self->name());
                    conn->forceClose();
                }
            } else {
                // Only react when the PRIMARY connection goes away.
                std::lock_guard lk(self->revConnMutex_);
                if (self->revConn_ == conn) {
                    self->revConn_.reset();
                    self->peerOnline_ = false;
                    if (self->connected_) {
                        self->connected_ = false;
                        DICE_LOG_WARN("OneBotV11「{}」反向 WS 客户端已断开。", self->name());
                    }
                }
            }
        });
        // TcpServer::start() MUST run on its own event-loop thread, otherwise
        // trantor aborts ("forbidden to run loop on threads other than event-loop
        // thread"). startAll() runs on the main loop, so dispatch into revLoop_.
        revLoop_->getLoop()->runInLoop([self]() { self->tcpServer_->start(); });
        DICE_LOG_INFO("OneBotV11「{}」反向 WS 正在监听端口 {}，等待协议端连接。", this->name(), port);
        return true;
    }

    // Handle data from the reverse WS TCP connection (raw, includes handshake)
    static std::string wsAcceptKey(const std::string& key) {
        // WebSocket accept key = base64(sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"))
        // Use embedded SHA1 implementation to avoid OpenSSL linking
        static const char* magic = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        std::string combined = key + magic;
        
        // Simple SHA1 implementation (public domain)
        uint32_t h0=0x67452301,h1=0xEFCDAB89,h2=0x98BADCFE,h3=0x10325476,h4=0xC3D2E1F0;
        std::vector<uint8_t> msg(combined.begin(), combined.end());
        uint64_t ml = msg.size() * 8;
        msg.push_back(0x80);
        while ((msg.size() % 64) != 56) msg.push_back(0);
        for (int i = 7; i >= 0; --i) msg.push_back((ml >> (i*8)) & 0xFF);
        
        for (size_t i = 0; i < msg.size(); i += 64) {
            uint32_t w[80];
            for (int j = 0; j < 16; ++j) w[j] = (msg[i+j*4]<<24)|(msg[i+j*4+1]<<16)|(msg[i+j*4+2]<<8)|msg[i+j*4+3];
            for (int j = 16; j < 80; ++j) { uint32_t t=w[j-3]^w[j-8]^w[j-14]^w[j-16]; w[j]=(t<<1)|(t>>31); }
            uint32_t a=h0,b=h1,c=h2,d=h3,e=h4;
            for (int j=0;j<80;++j){uint32_t f,k;if(j<20){f=(b&c)|(~b&d);k=0x5A827999;}else if(j<40){f=b^c^d;k=0x6ED9EBA1;}else if(j<60){f=(b&c)|(b&d)|(c&d);k=0x8F1BBCDC;}else{f=b^c^d;k=0xCA62C1D6;}uint32_t t=((a<<5)|(a>>27))+f+e+k+w[j];e=d;d=c;c=(b<<30)|(b>>2);b=a;a=t;}
            h0+=a;h1+=b;h2+=c;h3+=d;h4+=e;
        }
        unsigned char hash[20];
        for (int i=0;i<4;i++){hash[i]=(h0>>(24-8*i))&0xFF;hash[i+4]=(h1>>(24-8*i))&0xFF;hash[i+8]=(h2>>(24-8*i))&0xFF;hash[i+12]=(h3>>(24-8*i))&0xFF;hash[i+16]=(h4>>(24-8*i))&0xFF;}
        
        static const char* b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string result;
        int i = 0;
        for (; i + 3 <= 20; i += 3) {            // 6 full groups → 18 bytes / 24 chars
            uint32_t v = (hash[i]<<16)|(hash[i+1]<<8)|hash[i+2];
            result += b64[(v>>18)&0x3F]; result += b64[(v>>12)&0x3F];
            result += b64[(v>>6)&0x3F];  result += b64[v&0x3F];
        }
        // 20 % 3 == 2 remaining bytes → 3 chars + one '=' pad (SHA1 is always 20 bytes)
        uint32_t v = (hash[i]<<16)|(hash[i+1]<<8);
        result += b64[(v>>18)&0x3F]; result += b64[(v>>12)&0x3F];
        result += b64[(v>>6)&0x3F];  result += '=';
        return result;
    }

    void onRevWsData(const trantor::TcpConnectionPtr& conn, trantor::MsgBuffer* buf) {
        // Only ever process data from the one primary connection. Bytes buffered
        // on a rejected probe connection can still be delivered here — drop them
        // (and ensure that socket is closed) without touching any live state.
        // forceClose() must be called OUTSIDE the lock (see connection callback).
        {
            bool foreign;
            { std::lock_guard lk(revConnMutex_); foreign = (conn != revConn_); }
            if (foreign) { conn->forceClose(); return; }
        }

        // Accumulate into the PERSISTENT per-connection buffer. A single WebSocket
        // frame (e.g. a large get_group_member_list reply) can be split across
        // several TCP reads — consuming only complete frames and keeping the
        // remainder here is what prevents the "garbled half-frame" corruption.
        // recvMessageCallback always fires on revLoop_, so revBuffer_ needs no lock.
        revBuffer_.append(buf->peek(), buf->readableBytes());
        buf->retrieveAll();

        if (!connected_) {
            auto pos = revBuffer_.find("\r\n\r\n");
            if (pos == std::string::npos) return;   // wait for the full header block
            std::string headers = revBuffer_.substr(0, pos);
            std::string wsKey;
            std::string authorization;
            std::istringstream iss(headers);
            std::string line;
            while (std::getline(iss, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.size() > 14) {
                    std::string name = line.substr(0, 14);
                    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (name == "authorization:") {
                        authorization = line.substr(14);
                        authorization.erase(0, authorization.find_first_not_of(" \t"));
                    }
                }
                if (line.rfind("Sec-WebSocket-Key:", 0) == 0) {  // 18 chars
                    wsKey = line.substr(18);
                    wsKey.erase(0, wsKey.find_first_not_of(" \t"));
                    if (auto e = wsKey.find_last_not_of(" \t"); e != std::string::npos)
                        wsKey.erase(e + 1);
                }
            }
            // Not a WebSocket upgrade (e.g. a plain HTTP/browser probe): reply
            // politely and close. The disconnect callback frees the primary slot.
            if (wsKey.empty()) {
                conn->send("HTTP/1.1 426 Upgrade Required\r\n"
                           "Connection: close\r\nContent-Length: 0\r\n\r\n");
                conn->forceClose();
                revBuffer_.clear();
                return;
            }
            if (requireToken_ && (accessToken_.empty() || authorization != "Bearer " + accessToken_)) {
                DICE_LOG_WARN("OneBotV11「{}」反向 WS 握手令牌不符，已拒绝。", this->name());
                conn->send("HTTP/1.1 401 Unauthorized\r\n"
                           "Connection: close\r\nContent-Length: 0\r\n\r\n");
                conn->forceClose();
                revBuffer_.clear();
                return;
            }
            conn->send("HTTP/1.1 101 Switching Protocols\r\n"
                       "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Accept: " + wsAcceptKey(wsKey) + "\r\n\r\n");
            DICE_LOG_INFO("OneBotV11「{}」反向 WS 握手完成，正在同步账号资料。", this->name());
            connected_ = true;
            revBuffer_.erase(0, pos + 4);   // drop the handshake, keep any trailing frame bytes
            synchronizePeer();
            // fall through to parse any frames that arrived glued to the handshake
        }

        // Parse complete WebSocket frames out of revBuffer_, reassembling
        // fragmented messages (FIN bit) across continuation frames.
        const std::string& d = revBuffer_;
        size_t consumed = 0;
        while (d.size() - consumed >= 2) {
            const unsigned char* p = reinterpret_cast<const unsigned char*>(d.data()) + consumed;
            size_t avail = d.size() - consumed;
            bool fin = (p[0] & 0x80) != 0;
            uint8_t opcode = p[0] & 0x0F;
            bool masked = (p[1] & 0x80) != 0;
            uint64_t payloadLen = p[1] & 0x7F;
            size_t offset = 2;
            if (payloadLen == 126) { if (avail < 4) break; payloadLen = (p[2] << 8) | p[3]; offset = 4; }
            else if (payloadLen == 127) { if (avail < 10) break; payloadLen = 0; for (int i = 0; i < 8; i++) payloadLen = (payloadLen << 8) | p[2 + i]; offset = 10; }
            size_t maskOffset = offset;
            if (masked) offset += 4;
            if (avail < offset + payloadLen) break;   // incomplete frame — wait for more

            std::string payload;
            payload.resize(payloadLen);
            if (masked) {
                const unsigned char* mask = p + maskOffset;
                const unsigned char* src = p + offset;
                for (uint64_t i = 0; i < payloadLen; i++) payload[i] = src[i] ^ mask[i % 4];
            } else {
                payload.assign(reinterpret_cast<const char*>(p + offset), payloadLen);
            }
            consumed += offset + payloadLen;

            if (opcode == 0x8) {                         // Close
                connected_ = false;
                peerOnline_ = false;
                revBuffer_.clear();
                conn->forceClose();
                return;
            } else if (opcode == 0x9) {                  // Ping → Pong
                uint8_t pong[] = {0x8A, 0x00};
                conn->send(std::string(reinterpret_cast<char*>(pong), 2));
            } else if (opcode == 0xA) {                  // Pong — ignore
            } else if (opcode == 0x1 || opcode == 0x2) { // Text/Binary
                if (fin) onRawMessage(std::move(payload));
                else revFrag_ = std::move(payload);      // first fragment
            } else if (opcode == 0x0) {                  // Continuation
                revFrag_ += payload;
                if (fin) { onRawMessage(std::move(revFrag_)); revFrag_.clear(); }
            }
        }
        if (consumed) revBuffer_.erase(0, consumed);
    }

    // Send a cooked WebSocket text frame to the reverse-WS client
    bool sendRevWsFrame(const std::string& text) {
        std::lock_guard lk(revConnMutex_);
        if (!revConn_ || !revConn_->connected()) return false;
        std::string frame;
        frame += '\x81'; // FIN + Text opcode
        if (text.size() < 126) { frame += (char)text.size(); }
        else if (text.size() < 65536) { frame += (char)126; frame += (char)(text.size()>>8); frame += (char)(text.size()&0xFF); }
        else { frame += (char)127; for(int i=7;i>=0;i--) frame += (char)(text.size()>>(8*i)); }
        frame += text;
        revConn_->send(frame);
        return true;
    }

    /// Start the periodic (1-min) group-name refresh, once. Pulls group info
    /// quietly so cached group names stay current; failures are logged by the
    /// echo handler. Guarded so it's only ever scheduled a single time.
    void startGroupRefreshTimer() {
        bool expected = false;
        if (!refreshTimerStarted_.compare_exchange_strong(expected, true)) return;
        auto self = shared_from_this();
        drogon::app().getLoop()->runEvery(60.0, [self]() {
            if (self->connected_) self->refreshGroupList();
        });
    }

    /// 托管协议端：定时问 get_status，QQ 是否在线以它为准。未在线 5 秒一次，在线后 15 秒一次。
    /// 每次连上换一代，旧连接上的轮询自己停下，不会叠成好几条。
    void synchronizePeer() {
        peerStarting_ = managedPeer_;
        if (managedPeer_) {
            peerOnline_ = false;
            DICE_LOG_INFO("OneBotV11「{}」接口已连接，正在等待协议端完成登录。", this->name());
        } else {
            DICE_LOG_INFO("OneBotV11「{}」接口已连接，正在读取登录资料。", this->name());
            sendOneBotAction("get_login_info", json::object(), "login_info");
            sendOneBotAction("get_version_info", json::object(), "peer_version");
            refreshGroupList();
        }
        startGroupRefreshTimer();
        startPeerStatusPolling();
    }

    void startPeerStatusPolling() {
        if (!managedPeer_) return;
        const auto generation = ++peerPollGeneration_;
        pollPeerStatus(generation);
    }

    void pollPeerStatus(std::uint64_t generation) {
        if (stopping_ || !connected_ || generation != peerPollGeneration_) return;
        sendOneBotAction("get_status", json::object(), "peer_status");
        auto weak = std::weak_ptr<OneBotV11Adapter>(shared_from_this());
        const double delay = peerOnline_ ? kManagedStatusOnlineSec : kManagedStatusOfflineSec;
        drogon::app().getLoop()->runAfter(delay, [weak, generation]() {
            if (auto self = weak.lock()) self->pollPeerStatus(generation);
        });
    }

    /// Schedule a reconnect attempt (forward WS only). 退避策略：
    ///   前 10 次每 5 秒重连；第 11~20 次每 60 秒；超过 20 次暂停自动重连，状态置「连接超时」。
    void scheduleReconnect() {
        if (stopping_ || mode_ != "forward_ws") return;
        int attempt = ++reconnectAttempts_;
        if (managedPeer_) {
            // 本机回环，连一次几乎不花什么；协议端起来、扫完码就该立刻接上
            auto self = shared_from_this();
            drogon::app().getLoop()->runAfter(kManagedReconnectDelaySec, [self]() {
                if (!self->stopping_ && !self->connected_) self->start();
            });
            return;
        }
        if (attempt > kPauseAfterAttempts) {
            timedOut_ = true;
            lastError_ = "\xe8\xbf\x9e\xe6\x8e\xa5\xe8\xb6\x85\xe6\x97\xb6";  // 连接超时
            DICE_LOG_WARN("OneBotV11「{}」连续 {} 次连接失败，已暂停自动重连；请在面板手动重新连接。",
                          this->name(), kPauseAfterAttempts);
            return;
        }
        double delay = (attempt > kFastRetryAttempts) ? kSlowReconnectDelaySec : kReconnectDelaySec;
        auto self = shared_from_this();
        DICE_LOG_INFO("OneBotV11「{}」将在 {} 次重连时等待 {} 秒后尝试。", this->name(), attempt, delay);
        drogon::app().getLoop()->runAfter(delay, [self]() {
            if (!self->stopping_ && !self->connected_) self->start();
        });
    }

    // ─── OneBot v11 Protocol ─────────────────────────────────

    static int64_t nowSeconds() { return static_cast<int64_t>(std::time(nullptr)); }

    // 回声比对用的文字：只取文本段（CQ 码、@、图片都不算），去掉跨骰护栏的零宽空格。
    // 发出与收到两侧都用它，避免 CQ 转义（&amp;）或协议端对文本的处理不同造成认不出。
    static std::string echoText(const json& message) {
        std::string text;
        if (message.is_array()) {
            for (const auto& segment : message)
                if (segment.is_object() && segment.value("type", std::string()) == "text" &&
                    segment.contains("data") && segment["data"].is_object() &&
                    segment["data"].contains("text") && segment["data"]["text"].is_string())
                    text += segment["data"]["text"].get<std::string>();
        } else if (message.is_string()) {
            const auto& cq = message.get_ref<const std::string&>();
            std::string plain;
            for (size_t i = 0; i < cq.size();) {
                if (cq.compare(i, 4, "[CQ:") == 0) {
                    const auto end = cq.find(']', i);
                    if (end != std::string::npos) { i = end + 1; continue; }
                }
                plain += cq[i++];
            }
            text = cqUnescape(plain);
        }
        std::string out;
        out.reserve(text.size());
        for (size_t i = 0; i < text.size();) {
            if (text.compare(i, 3, "\xE2\x80\x8B") == 0) { i += 3; continue; }
            out += text[i++];
        }
        return normalizeEcho(out);
    }

    static int imageCount(const json& message) {
        int count = 0;
        if (message.is_array()) {
            for (const auto& segment : message)
                if (segment.is_object() && segment.value("type", std::string()) == "image") ++count;
        } else if (message.is_string()) {
            const auto& cq = message.get_ref<const std::string&>();
            for (auto at = cq.find("[CQ:image"); at != std::string::npos; at = cq.find("[CQ:image", at + 1)) ++count;
        }
        return count;
    }

    // 聊天窗口里显示的原文：CQ 码形式，去掉跨骰护栏插的零宽空格。
    static std::string recordedContent(const json& message) {
        std::string cq;
        if (message.is_string()) {
            cq = message.get<std::string>();
        } else if (message.is_array()) {
            for (const auto& segment : message) {
                if (!segment.is_object()) continue;
                const auto type = segment.value("type", std::string());
                const json data = segment.contains("data") && segment["data"].is_object() ? segment["data"] : json::object();
                if (type == "text") {
                    if (data.contains("text") && data["text"].is_string()) cq += cqEscape(data["text"].get<std::string>(), false);
                    continue;
                }
                cq += "[CQ:" + type;
                for (const auto& [key, value] : data.items())
                    cq += "," + key + "=" + cqEscape(value.is_string() ? value.get<std::string>() : value.dump(), true);
                cq += ']';
            }
        }
        static const std::string kGuard = "\xE2\x80\x8B";
        for (auto at = cq.find(kGuard); at != std::string::npos; at = cq.find(kGuard, at)) {
            const auto next = cq.substr(at + kGuard.size(), 3);
            const bool guardsPrefix = !next.empty() && (next[0] == '.' || next[0] == '!' || next[0] == '/'
                || next == "\xE3\x80\x82" || next == "\xEF\xBC\x81" || next == "\xEF\xBC\x8F");
            if (guardsPrefix) cq.erase(at, kGuard.size());
            else at += kGuard.size();
        }
        return cq;
    }

    bool trackSend(const std::string& requestId, const std::string& action, const json& params,
                   OutgoingTracker::Notify notify) {
        if (action != "send_group_msg" && action != "send_private_msg" && action != "send_msg") return false;
        if (!params.is_object() || !params.contains("message")) return false;
        const auto type = params.value("message_type", std::string());
        const bool group = action == "send_group_msg" || type == "group" ||
            (action == "send_msg" && type.empty() && params.contains("group_id"));
        const auto target = jsonField(params, group ? "group_id" : "user_id");
        if (target.empty() || target == "0") return false;
        const auto& message = params["message"];
        OutgoingTracker::Send send;
        send.scope = (group ? "g:" : "p:") + target;
        send.text = echoText(message);
        send.images = imageCount(message);
        send.notify = std::move(notify);
        auto& record = send.record;
        record.type = group ? MessageType::kGroup : MessageType::kPrivate;
        record.platform = platform();
        record.adapterId = id_;
        record.fromSelf = true;
        record.selfId = getLoginId();
        record.senderId = record.selfId;
        record.senderName = getLoginName();
        if (record.senderName.empty()) record.senderName = "\xe9\xaa\xb0\xe5\xa8\x98";  // 骰娘
        record.targetId = target;
        record.rawContent = recordedContent(message);
        record.content = record.rawContent;
        record.timestamp = nowSeconds();
        tracker_.submit(requestId, std::move(send), nowSeconds());
        startTrackerSweep();
        return true;
    }

    void startTrackerSweep() {
        bool expected = false;
        if (!trackerSweepStarted_.compare_exchange_strong(expected, true)) return;
        drogon::app().getLoop()->runEvery(10.0, [weak = weak_from_this()] {
            if (auto self = weak.lock()) self->dispatchTracked(self->tracker_.sweep(nowSeconds()));
        });
    }

    void dispatchTracked(std::vector<OutgoingTracker::Event> events) {
        for (auto& event : events) {
            if (event.outcome == OutgoingTracker::Outcome::kUnconfirmed)
                DICE_LOG_WARN("OneBotV11「{}」发往 {} 的消息两分钟内没有收到平台确认，可能没有送达。",
                              this->name(), event.record.targetId);
            if (event.recordIt) {
                std::vector<MessageCallback> callbacks;
                { std::lock_guard lock(outgoingCallbackMutex_); callbacks = outgoingCallbacks_; }
                for (auto& callback : callbacks) {
                    try { callback(event.record); }
                    catch (...) { DICE_LOG_EXCEPTION("OneBotV11 outgoing message record"); }
                }
            }
            if (event.notify) {
                try { event.notify(event.outcome, event.messageId, event.error); }
                catch (...) { DICE_LOG_EXCEPTION("OneBotV11 panel send notification"); }
            }
        }
    }

    // 协议端读不到本地图片时改用 base64 重发，沿用原登记；重发提交不了就按原失败处理。
    bool retryLocalImageSend(const std::string& echo) {
        PendingImageSend pending;
        {
            std::lock_guard<std::mutex> lk(dataMutex_);
            auto it = pendingImageSends_.find(echo);
            if (it == pendingImageSends_.end()) return false;
            pending = it->second;
            pendingImageSends_.erase(it);
        }
        if (!pending.params.contains("message") || !imgsend::rewriteLocalImagesToBase64(pending.params["message"]))
            return false;
        DICE_LOG_INFO("OneBotV11 '{}': local image send failed, retrying via base64", this->name());
        const auto retry = "imgb64:" + std::to_string(++echoSeq_);
        tracker_.retried(echo, retry);
        bool submitted = false;
        try { submitted = sendOneBotAction(pending.action, pending.params, retry, {}, false); } catch (...) {}
        if (!submitted) tracker_.retried(retry, echo);
        return submitted;
    }

    bool sendOneBotAction(const std::string& action, const json& params,
                          const std::string& echo = "", OutgoingTracker::Notify notify = {},
                          bool track = true) {
        if ((action == "send_private_msg" && (!params.contains("user_id") || !OneBotAccountIdentity::validId(params["user_id"])))
            || (action == "send_group_msg" && (!params.contains("group_id") || !OneBotAccountIdentity::validId(params["group_id"])))) {
            DICE_LOG_WARN("OneBotV11「{}」发送目标无效，未提交平台请求 {}。", this->name(), action);
            return false;
        }
        auto outgoing = prepareActionLog("OneBotV11「" + this->name() + "」", action, params);
        if (!connected_) {
            if (outgoing) outgoing->failed("适配器尚未连接，没有提交平台");
            else DICE_LOG_DEBUG("OneBotV11「{}」未连接，跳过接口请求 {}。", this->name(), action);
            return false;
        }
        json req{{"action", action}, {"params", params}};
        const bool remember = !action.starts_with("get_") || action == "get_msg";
        std::string requestEcho = echo;
        if (requestEcho.empty() && managedPeer_
            && (action == "send_group_msg" || action == "send_private_msg")
            && imgsend::messageHasLocalImage(params.contains("message") ? params["message"] : json())) {
            requestEcho = "imglocal:" + std::to_string(++echoSeq_);
            std::lock_guard<std::mutex> lk(dataMutex_);
            while (pendingImageSends_.size() >= 64) pendingImageSends_.erase(pendingImageSends_.begin());
            pendingImageSends_[requestEcho] = PendingImageSend{action, params};
        }
        req["echo"] = requestEcho.empty() ? std::to_string(++echoSeq_) : requestEcho;
        const auto requestId = req["echo"].get<std::string>();
        const bool tracked = track && trackSend(requestId, action, params, std::move(notify));
        if (remember) diag::TrafficRing::instance().add(id_, "out", dumpJsonUtf8Safe(req));
        auto untrack = [&] { if (tracked) tracker_.cancel(requestId); };
        if (outgoing) {
            std::lock_guard lock(outboundLogMutex_);
            // No unbounded map when a protocol peer omits send responses.
            while (pendingOutboundLogs_.size() >= 512) pendingOutboundLogs_.erase(pendingOutboundLogs_.begin());
            pendingOutboundLogs_.insert_or_assign(requestId, *outgoing);
        }
        try {
            if (mode_ == "reverse_ws") {
                if (!sendRevWsFrame(dumpJsonUtf8Safe(req))) {
                    untrack();
                    if (outgoing) outgoing->failed("反向 WS 客户端已断开，没有提交发送");
                    std::lock_guard lock(outboundLogMutex_); pendingOutboundLogs_.erase(requestId);
                    std::lock_guard lk(dataMutex_); pendingImageSends_.erase(requestId);
                    return false;
                }
            } else if (auto conn = wsClient_ ? wsClient_->getConnection() : nullptr; conn && conn->connected()) {
                conn->send(dumpJsonUtf8Safe(req));
            } else {
                untrack();
                if (outgoing) outgoing->failed("平台连接不可用，没有提交发送");
                std::lock_guard lock(outboundLogMutex_); pendingOutboundLogs_.erase(requestId);
                std::lock_guard lk(dataMutex_); pendingImageSends_.erase(requestId);
                return false;
            }
            if (outgoing) outgoing->submitted();
            return true;
        } catch (...) {
            untrack();
            if (outgoing) outgoing->failed(describeException(std::current_exception()));
            std::lock_guard lock(outboundLogMutex_); pendingOutboundLogs_.erase(requestId);
            std::lock_guard lk(dataMutex_); pendingImageSends_.erase(requestId);
            throw;
        }
    }

public:
    // Runtime toggle: true = dump raw OneBot JSON events; false = human-readable.
    // Settable from config (log.raw_events) and the web admin (/api/system/log-mode).
    inline static std::atomic<bool> s_rawEventLog{false};

    // 自响应：true = 也处理骰娘账号自身发出的消息（post_type=message_sent），
    // 允许用骰娘账号发指令自控。默认关。config dice/respond_self + /api/system/respond-self。
    inline static std::atomic<bool> s_respondSelf{false};

private:
    void onRawMessage(std::string&& raw) {
        const bool rawMode = s_rawEventLog.load();
        try {
            auto j = json::parse(raw);
            identity_.observeEvent(j); // self_id is available even before login-info responses.
            // 诊断包：事件全留（心跳除外）；接口回应只留发送类与失败的，轮询结果会把环形缓冲挤满。
            if (j.contains("post_type")) {
                if (j.value("meta_event_type", std::string()) != "heartbeat")
                    diag::TrafficRing::instance().add(id_, "in", raw);
            } else if (j.contains("echo")) {
                const auto echo = j["echo"].is_string() ? j["echo"].get<std::string>() : std::string();
                const bool failedReply = j.value("status", std::string("ok")) == "failed";
                if (failedReply || echo.starts_with("panel-chat:") || tracker_.tracks(echo))
                    diag::TrafficRing::instance().add(id_, "in", raw);
            }
            // 详细模式：每个事件输出一条「完整可读解释」（取代原来截断到 200 字节
            // 的原始 JSON 转储——那个既不完整又不知所谓，尤其图片/复杂消息）。简洁模式下
            // 仍由后面的 收↩/事件 行处理（且静音心跳与接口成功响应）。
            if (rawMode && j.value("post_type", std::string()) != "message" && j.value("post_type", std::string()) != "message_sent"
                && !j.contains("echo") && j.value("meta_event_type", std::string()) != "heartbeat")
                DICE_LOG_DEBUG("OneBotV11「{}」协议事件：{}", this->name(), interpretEvent(j));

            // Handle post_type: message events. 自响应开启时，也把骰娘账号自身
            // 发出的消息（post_type=message_sent）当作消息处理，用于自控。
            std::string postType = j.contains("post_type") ? j.value("post_type", std::string()) : "";
            // 自身消息可能来自 post_type=message_sent（NapCat 扩展），也可能是
            // post_type=message 且 user_id==self_id（部分实现/配置）。两种都算「自身」。
            std::string mSelfId = jsonField(j, "self_id");
            std::string mUserId = jsonField(j, "user_id");
            bool isSelf = (postType == "message_sent")
                        || (postType == "message" && !mSelfId.empty() && mUserId == mSelfId);
            // 自响应未开启时，骰娘账号自身的消息不进指令管线（保持默认不自触发），
            // 但操作者在手机等其他客户端发的消息仍要进聊天窗口，所以照常解析、只做记录。
            const bool recordOnly = isSelf && !s_respondSelf.load();
            if (recordOnly && (postType == "message" || postType == "message_sent")) {
                // 首次收到时打一条提示，帮助区分「NapCat 未转发自身消息」（无此日志）与「开关未开」（有此日志）。
                static std::atomic<bool> s_selfHintShown{false};
                if (!s_selfHintShown.exchange(true))
                    DICE_LOG_INFO("检测到骰娘账号自身消息——只记入聊天窗口；如需用骰娘账号自控，请在系统设置开启「自响应消息」");
            }
            if (postType == "message" || (isSelf && postType == "message_sent")) {
                Message msg;
                msg.fromSelf = isSelf;
                msg.recordOnly = recordOnly;
                // message_id / message_seq may arrive as an integer (NapCat) or a
                // string depending on the OneBot implementation — handle both.
                msg.id = jsonField(j, "message_id");
                if (msg.id.empty()) msg.id = jsonField(j, "message_seq");
                msg.platform = platform();   // "onebot_v11" — used for i18n locale resolution
                msg.selfId = jsonField(j, "self_id");  // which bot received this (multi-bot targeting)
                msg.adapterId = id_;          // which adapter received this (for .dismiss etc.)
                msg.timestamp = j.value("time", (int64_t)0);

                // Parse message content — supports both string and array format.
                // @ mentions are collected into atList (for account targeting) and
                // kept OUT of content so the command text stays clean.
                auto& rawMsg = j["message"];
                std::string text;        // clean text for command parsing
                std::string cqContent;   // CQ-coded (text+image+at+face) for log transcript
                std::string disp;        // human-readable, ordered (text/@xx/[图片]/[表情])
                if (rawMsg.is_string()) {
                    // String format embeds @ as [CQ:at,qq=..]; pull those into
                    // atList (so multi-bot @-targeting / 代骰 work) while stripping
                    // CQ codes out of the command text. The raw string keeps the
                    // CQ codes (incl. images) for the transcript.
                    std::string s = rawMsg.get<std::string>();
                    cqContent = s;
                    constexpr std::string_view prefix = "[CQ:reply,id=";
                    if (const auto pos = s.find(prefix); pos != std::string::npos) {
                        const auto start = pos + prefix.size();
                        const auto end = s.find_first_of(",]", start);
                        if (end != std::string::npos && end > start)
                            msg.extra["quoted_message_id"] = s.substr(start, end - start);
                    }
                    if (auto rp = s.find("[CQ:record,"); rp != std::string::npos) {
                        auto re = s.find(']', rp);
                        std::string inner = s.substr(rp, re == std::string::npos ? std::string::npos : re - rp);
                        auto field = [&](const std::string& k) {
                            auto at = inner.find("," + k + "=");
                            if (at == std::string::npos) return std::string();
                            at += k.size() + 2;
                            return inner.substr(at, inner.find(',', at) == std::string::npos ? std::string::npos : inner.find(',', at) - at);
                        };
                        if (!msg.extra.is_object()) msg.extra = json::object();
                        msg.extra["records"] = json::array({{{"file", field("file")}, {"url", field("url")}, {"path", field("path")}}});
                    }
                    text = stripCQCollectAt(s, msg);
                    disp = cqToDisplay(s);   // codes → [图片]/[表情]/@xx in original order
                    // openopq（v1.3.0-rc.1）把消息里所有 @ 提到最前面写成 [CQ:at]，正文里却还留着
                    // 「@昵称」原文：「@骰娘 .r」到这里成了 at + 「@骰娘 .r」，去掉 @ 之后不以句点开头，
                    // 指令就认不出来。按开头 at 的个数，摘掉正文开头同样多个「@xxx」。
                    if (managedPeer_ && !msg.atList.empty() && s.rfind("[CQ:at,", 0) == 0) {
                        disp = text;   // 正文里本来就有「@昵称」，比 @QQ号 好读
                        text = stripMentionEchoes(text, msg.atList.size());
                    }
                } else if (rawMsg.is_array()) {
                    // OneBot array message: [{"type":"text","data":{"text":"hello"}}, ...]
                    for (auto& seg : rawMsg) {
                        const std::string segType = seg.value("type", "");
                        const auto& data = seg.contains("data") ? seg["data"] : json::object();
                        disp += segToDisplay(segType, data);  // ordered readable form
                        if (segType == "text") {
                            std::string t = data.value("text", "");
                            text += t; cqContent += t;
                        } else if (segType == "at") {
                            std::string qq = jsonField(data, "qq");          // string or number
                            msg.addMention(qq, jsonField(data, "name"));
                            if (!qq.empty()) cqContent += "[CQ:at,qq=" + qq + "]";
                        } else if (segType == "image") {
                            std::string url = jsonField(data, "url");
                            std::string file = jsonField(data, "file");
                            std::string ref = !url.empty() ? url : file;     // url is viewable; file as fallback
                            if (!ref.empty()) cqContent += "[CQ:image,file=" + ref + "]";
                        } else if (segType == "mface" || segType == "marketface" || segType == "bface") {
                            cqContent += chatStickerCode(data);
                        } else if (segType == "reply") {
                            const auto id = jsonField(data, "id");
                            msg.extra["quoted_message_id"] = id;
                            if (!id.empty()) cqContent += "[CQ:reply,id=" + cqEscape(id, true) + "]";
                        } else if (segType == "face" || segType == "sface") {
                            auto id = jsonField(data, "id");
                            if (id.empty()) id = jsonField(data, "face_id");
                            cqContent += !id.empty() && id.find_first_not_of("0123456789") == std::string::npos
                                ? "[CQ:face,id=" + id + "]" : "[表情]";
                        } else if (segType == "file") {
                            // NTQQ 群文件可作为消息段到达（NapCat）。带出可下载引用，
                            // 模拟聊天/记录里渲染成文件条目（file_id 供 get_group_file_url）。
                            std::string fname = data.value("file", data.value("name", std::string()));
                            std::string fid = jsonField(data, "file_id");
                            std::string fsize = jsonField(data, "file_size");
                            cqContent += "[CQ:file,name=" + fname + ",id=" + fid + ",size=" + fsize + "]";
                        } else if (segType == "record") {
                            // 语音只记在 extra 里供 AI 语音识别取用，不进 rawContent（记录/日志照旧显示「[语音]」）。
                            if (!msg.extra.is_object()) msg.extra = json::object();
                            if (!msg.extra.contains("records")) msg.extra["records"] = json::array();
                            msg.extra["records"].push_back({{"file", jsonField(data, "file")}, {"url", jsonField(data, "url")},
                                                            {"path", jsonField(data, "path")}});
                        }
                    }
                }
                // rawContent keeps the CQ-coded original (so .log transcripts can
                // still resolve images); displayContent is the readable form for
                // logs/transcripts/模拟聊天; content is the cleaned command text.
                msg.rawContent = cqContent;
                msg.displayContent = disp.empty() ? text : disp;
                msg.content = text;

                auto msgType = j.value("message_type", "group");
                if (msgType == "private") {
                    msg.type = MessageType::kPrivate;
                    msg.senderId = std::to_string(j.value("user_id", 0LL));
                    // 自身私聊消息(message_sent)里 user_id=自己，对话对象在 target_id；
                    // 回复要发到对方私聊窗口，而不是发给自己。普通私聊 target_id 缺省=user_id。
                    if (isSelf) {
                        std::string tgt = jsonField(j, "target_id");
                        msg.targetId = (!tgt.empty() && tgt != "0") ? tgt : msg.senderId;
                    } else {
                        msg.targetId = msg.senderId;
                    }
                } else if (msgType == "guild") {
                    msg.type = MessageType::kChannel;
                    msg.senderId = std::to_string(j.value("user_id", 0LL));
                    msg.targetId = std::to_string(j.value("channel_id", 0LL));
                    msg.extra["guild_id"] = j.value("guild_id", "");
                } else {
                    msg.type = MessageType::kGroup;
                    msg.senderId = std::to_string(j.value("user_id", 0LL));
                    msg.targetId = std::to_string(j.value("group_id", 0LL));
                    // Resolve group name from cache (populated via get_group_list API response)
                    auto gnIt = groupNames_.find(msg.targetId);
                    if (gnIt != groupNames_.end()) msg.extra["groupName"] = gnIt->second;
                }

                // Sender display name: use the user's real QQ nickname (fresh every
                // message), NOT the group card — because .sn rewrites the card with a
                // stat string ("名字 san77/99 hp10000/10000 …"), which must never
                // become the {nick} we show. The card is kept in extra for reference.
                if (j.contains("sender") && j["sender"].is_object()) {
                    const auto& s = j["sender"];
                    msg.senderName = s.value("nickname", "");
                    if (msg.senderName.empty()) msg.senderName = s.value("card", "");
                    msg.extra["card"] = s.value("card", "");
                    msg.extra["role"] = msg.type != MessageType::kGroup ? s.value("role", "")
                        : onebot_members::senderRole(s.value("role", ""), managedPeer_ || openopqPeer_, memberRole(msg.targetId, msg.senderId));
                    if (msg.type == MessageType::kGroup && !msg.targetId.empty()) {
                        std::lock_guard<std::mutex> lk(dataMutex_);
                        memberSnapshots_[msg.targetId].remember(msg.senderId, s, msg.targetId);
                    }
                }
                // 托管的协议端（openopq v1.3.0-rc.1）私聊推送里没有昵称，也不支持
                // get_stranger_info / get_friend_list，没处查。记下在群里见过的 QQ 昵称
                // （只记 nickname，不记群名片——名片可能被 .sn 改成属性串），私聊缺名时借用。
                if (managedPeer_ && !msg.senderId.empty()) {
                    const std::string nick = j.contains("sender") && j["sender"].is_object()
                        ? j["sender"].value("nickname", std::string()) : std::string();
                    std::lock_guard<std::mutex> lk(dataMutex_);
                    if (!nick.empty()) {
                        if (seenNicknames_.size() >= kSeenNicknameLimit && !seenNicknames_.count(msg.senderId))
                            seenNicknames_.clear();
                        seenNicknames_[msg.senderId] = nick;
                    } else if (msg.senderName.empty()) {
                        const auto known = seenNicknames_.find(msg.senderId);
                        if (known != seenNicknames_.end()) msg.senderName = known->second;
                    }
                }

                msg.extra["raw"] = j;
                // AdapterManager logs one normalized, readable inbound record.

                // 本号副本：骰娘账号自身的消息若是本程序发出、平台推回的那条 → 它也是
                // 这条发送的确认；丢弃副本，不重复记录、不进管线（否则会无限自触发）。
                // 认不出来的才是操作者在其他客户端手打的，照常记录或处理。
                if (isSelf && (msg.type == MessageType::kGroup || msg.type == MessageType::kPrivate)) {
                    std::vector<OutgoingTracker::Event> confirmed;
                    const auto scope = (msg.type == MessageType::kGroup ? "g:" : "p:") + msg.targetId;
                    if (tracker_.echo(scope, echoText(j["message"]), imageCount(j["message"]), msg.id,
                                      nowSeconds(), confirmed)) {
                        dispatchTracked(std::move(confirmed));
                        return;
                    }
                }
                // Notify registered callbacks (→ CommandRouter)
                for (auto& cb : messageCallbacks_) {
                    cb(msg);
                }
            }
            // Handle post_type: notice / request events (group join, friend add,
            // friend/group requests, poke). Abstracted into BotEvent for the engine.
            else if (j.contains("post_type") &&
                     (j["post_type"] == "notice" || j["post_type"] == "request")) {
                handlePlatformEvent(j);
            }
            // Handle echo responses (api call results)
            else if (j.contains("echo")) {
                std::string echo = j["echo"].is_string() ? j["echo"].get<std::string>() : "";
                json d = j.contains("data") ? j["data"] : json(nullptr);
                bool failed = j.value("status", std::string("ok")) == "failed" ||
                    (j.contains("retcode") && j["retcode"].is_number_integer() && j["retcode"].get<int>() != 0);
                std::optional<OutboundAttempt> outgoing;
                {
                    std::lock_guard lock(outboundLogMutex_);
                    const auto found = pendingOutboundLogs_.find(echo);
                    if (found != pendingOutboundLogs_.end()) { outgoing = found->second; pendingOutboundLogs_.erase(found); }
                }
                if (outgoing) {
                    if (failed) outgoing->failed(fmt::format("平台拒绝请求（错误码 {}）：{}",
                        j.value("retcode", -1), j.value("message", j.value("wording", std::string("平台未提供具体原因")))));
                    else outgoing->accepted(d.is_object() ? jsonField(d, "message_id") : "");
                }
                if (tracker_.tracks(echo)) {
                    // A local image the protocol peer could not read is sent again
                    // as base64 under the same registration.
                    if (!(failed && echo.starts_with("imglocal:") && retryLocalImageSend(echo)))
                        dispatchTracked(tracker_.answered(echo, !failed, d.is_object() ? jsonField(d, "message_id") : "",
                            fmt::format("平台拒绝发送（错误码 {}）：{}", j.value("retcode", -1),
                                j.value("message", j.value("wording", std::string("平台未提供具体原因")))),
                            nowSeconds()));
                }
                if (echo.starts_with("panel-chat:")) {
                    if (failed) {
                        // Keep the platform's reason so the panel can show why it was refused.
                        resolvePanelReply(echo, json{{"__panel_rejected", fmt::format("平台拒绝发送（错误码 {}）：{}",
                            j.value("retcode", -1), j.value("message", j.value("wording", std::string("平台未提供具体原因"))))}}, false);
                    } else {
                        resolvePanelReply(echo, d, true);
                    }
                    return;
                }
                // Group-file upload fallback: a local-path attempt (echo "ufup:*")
                // that fails (e.g. remote OneBot can't stat the path) is retried as
                // base64:// instead of just being logged as a failure.
                if (echo.rfind("ufup:", 0) == 0) {
                    PendingUpload pu; bool have = false;
                    {
                        std::lock_guard<std::mutex> lk(dataMutex_);
                        auto it = pendingUploads_.find(echo);
                        if (it != pendingUploads_.end()) { pu = it->second; have = true; pendingUploads_.erase(it); }
                    }
                    if (failed && have) {
                        DICE_LOG_INFO("OneBotV11 '{}': local group-file upload failed, retrying via base64", this->name());
                        uploadGroupFileBase64(pu.groupId, pu.name, pu.content);
                    }
                    return;  // handled (success → nothing more to do)
                }
                if (echo.rfind("imglocal:", 0) == 0) {
                    // Retried above when it failed; a stale entry is all that is left.
                    std::lock_guard<std::mutex> lk(dataMutex_);
                    pendingImageSends_.erase(echo);
                    return;
                }
                // 同步调用（invokeAction）的响应 → 兑现等待中的 promise。
                if (echo.rfind("invoke:", 0) == 0) {
                    std::shared_ptr<std::promise<json>> pr;
                    {
                        std::lock_guard<std::mutex> lk(invokeMutex_);
                        auto it = pendingInvokes_.find(echo);
                        if (it != pendingInvokes_.end()) { pr = it->second; pendingInvokes_.erase(it); }
                    }
                    if (pr) { try { pr->set_value(j); } catch (...) {} }
                    return;
                }
                // 群名反查（get_group_info）响应 → 缓存 group_name。
                if (echo.rfind("ginfo:", 0) == 0) {
                    std::string gid = echo.substr(6);
                    std::lock_guard<std::mutex> lk(dataMutex_);
                    ginfoInflight_.erase(gid);
                    if (d.is_object()) {
                        std::string gname = d.value("group_name", std::string());
                        if (!gname.empty() && gname != gid) {
                            groupNames_[gid] = gname;               // 供 getGroupName / 通知显示真名
                            if (groupList_.count(gid)) groupList_[gid] = gname;
                        }
                    }
                    return;
                }
                // Surface FAILED API calls (e.g. set_group_ban/set_group_card rejected
                // for lack of permission or bad params) — otherwise they fail silently.
                // 成员与角色查询只用于刷新缓存，失败（如机器人已不在该群）按调试信息记录。
                // 内置登录恢复期间只降低已知的“尚未登录”查询响应；不按缓存账号 ID
                // 判断就绪，也不隐藏其他接口错误或发送失败。
                const bool awaitingLogin = onebot_login::expectedWait(managedPeer_, peerOnline_, echo, j);
                const bool cacheLookup = echo.rfind("role:", 0) == 0 || echo.rfind("members:", 0) == 0
                    || echo == "peer_version" || awaitingLogin;
                if (failed && echo.rfind("role:", 0) == 0) {
                    const std::string tail = echo.substr(5);
                    const auto sep = tail.rfind(':');
                    const std::string gid = sep == std::string::npos ? tail : tail.substr(0, sep);
                    if (sep == std::string::npos || tail.substr(sep + 1) == getLoginId()) {
                        std::lock_guard<std::mutex> lk(dataMutex_);
                        selfRoleMissingAt_[gid] = std::chrono::steady_clock::now();
                    }
                }
                if (failed && !outgoing && cacheLookup) {
                    DICE_LOG_DEBUG("OneBotV11「{}」缓存查询未成功（错误码 {}）：{}", this->name(),
                                   j.contains("retcode") ? j["retcode"].dump() : std::string("?"),
                                   j.value("message", j.value("wording", std::string("平台未提供具体原因"))));
                } else if (failed && !outgoing) {
                    DICE_LOG_WARN("OneBotV11「{}」接口操作未成功（错误码 {}）：{}", this->name(),
                                  j.contains("retcode") ? j["retcode"].dump() : std::string("?"),
                                  j.value("message", j.value("wording", std::string("平台未提供具体原因"))));
                }
                if (echo == "glist") {
                    // Group-info pull: silent on success (per spec), log only failures.
                    if (!d.is_array() && awaitingLogin) {
                        DICE_LOG_DEBUG("OneBotV11「{}」协议端尚未登录，群列表稍后再取。", this->name());
                    } else if (!d.is_array()) {
                        DICE_LOG_ERROR("OneBotV11「{}」群列表刷新失败，保留已有缓存；平台状态 {}。", this->name(),
                                       j.value("status", std::string("?")));
                    } else {
                        std::vector<std::string> needName;   // 协议端没给名字、待 get_group_info 反查
                        {
                        std::lock_guard<std::mutex> lk(dataMutex_);
                        groupList_.clear();
                        for (auto& g : d) {
                            std::string gid = jsonField(g, "group_id");
                            if (gid.empty()) continue;
                            std::string gname = g.value("group_name", std::string());
                            if (gname.empty()) gname = gid;               // 无名 → 先占位为号码
                            groupList_[gid] = gname;
                            // 不用「无名占位」覆盖此前 get_group_info 反查到的真名。
                            auto ex = groupNames_.find(gid);
                            bool haveReal = ex != groupNames_.end() && !ex->second.empty() && ex->second != gid;
                            if (!haveReal) groupNames_[gid] = gname;
                            if (gname == gid && !haveReal) needName.push_back(gid);
                            if (g.contains("member_count") && g["member_count"].is_number())
                                groupCount_[gid] = g["member_count"].get<int>();
                        }
                        }   // 释放锁后再反查（requestGroupInfo 内部会再锁 dataMutex_）
                        for (auto& gid : needName) requestGroupInfo(gid);
                        DICE_LOG_DEBUG("OneBotV11「{}」群列表刷新完成：返回 {} 个群聊，已更新本地缓存。", this->name(), d.size());
                    }
                } else if (echo == "flist") {
                    // friend-list pull — cache count + uid list (silent on success).
                    if (d.is_array()) {
                        std::lock_guard<std::mutex> lk(dataMutex_);
                        friendCount_ = (int)d.size();
                        friendList_.clear();
                        friendNames_.clear();
                        for (auto& f : d) {
                            std::string uid = jsonField(f, "user_id");
                            if (!uid.empty()) friendList_.push_back(uid);
                            if (!uid.empty() && f.contains("nickname") && f["nickname"].is_string())
                                friendNames_[uid]=f["nickname"].get<std::string>();
                        }
                        DICE_LOG_DEBUG("OneBotV11「{}」好友列表刷新完成：返回 {} 位好友，已更新本地缓存。", this->name(), d.size());
                    }
                } else if (echo.rfind("history:", 0) == 0) {
                    // 历史消息 → 打包成 kGroupHistory 事件回流给引擎入库。
                    const json* msgs = nullptr;
                    if (d.is_object() && d.contains("messages") && d["messages"].is_array()) msgs = &d["messages"];
                    else if (d.is_array()) msgs = &d;
                    if (msgs) {
                        BotEvent hv;
                        hv.type = EventType::kGroupHistory;
                        hv.platform = platform(); hv.adapterId = id_;
                        hv.selfId = getLoginId();
                        hv.groupId = echo.substr(8);
                        hv.extra = json{{"messages", *msgs}};
                        DICE_LOG_INFO("OneBotV11「{}」已取得群 {} 的历史消息，共 {} 条。",
                                      this->name(), hv.groupId, msgs->size());
                        for (auto& cb : eventCallbacks_) cb(hv);
                    }
                } else if (echo.rfind("members:", 0) == 0 && d.is_array()) {
                    std::string gid = echo.substr(8);
                    std::lock_guard<std::mutex> lk(dataMutex_);
                    memberLists_[gid] = d;
                    memberSnapshots_[gid] = onebot_members::snapshot(d, gid);
                    roleCache_.putList(gid, d);
                    for (auto& m : d)
                        if (jsonField(m, "user_id") == getLoginId()) { selfRole_[gid] = m.value("role", "member"); break; }
                } else if (echo.rfind("role:", 0) == 0 && d.is_object()) {
                    const std::string tail = echo.substr(5);
                    const std::string role = d.value("role", "member");
                    std::lock_guard<std::mutex> lk(dataMutex_);
                    const auto sep = tail.rfind(':');
                    if (sep == std::string::npos) {
                        // legacy format: role:<gid> (bot's own role only)
                        selfRole_[tail] = role;
                    } else {
                        const std::string gid = tail.substr(0, sep);
                        const std::string uid = tail.substr(sep + 1);
                        if (uid == getLoginId()) { selfRole_[gid] = role; selfRoleMissingAt_.erase(gid); }
                        if (!gid.empty() && !uid.empty()) {
                            // 查询失败时回应里没有身份，不能记成 member。
                            if (!failed) roleCache_.put(gid, uid, onebot_members::RoleCache::roleOf(d));
                            if (!failed && onebot_members::id(d) == uid)
                                memberSnapshots_[gid].remember(uid, d, gid);
                        }
                    }
                } else if (echo == "login_info" && !failed && d.is_object()) {
                    // A stranger/member API object is not the bot's identity.
                    identity_.observeLoginInfo(d);
                    observeLoginDisplayName(getLoginName(), getLoginId());
                } else if (echo == "login_info" && failed && managedPeer_) {
                    // 托管的协议端还没扫码登录：连得上，但取不到账号。过一会儿再取，
                    // 取到之后顺带刷新群列表——连上那一刻刷的那次是空的。
                    auto self = shared_from_this();
                    drogon::app().getLoop()->runAfter(kManagedLoginInfoRetrySec, [self]() {
                        if (self->stopping_ || !self->connected_ || !self->peerOnline_) return;
                        self->sendOneBotAction("get_login_info", json::object(), "login_info_retry");
                    });
                } else if (echo == "peer_version") {
                    // 自行运行、当作普通 OneBot 接入的 openopq，身份同样不可信。
                    if (!failed && d.is_object() && d.contains("app_name") && d["app_name"].is_string())
                        openopqPeer_ = d["app_name"].get<std::string>() == "openopq";
                } else if (echo == "peer_status") {
                    const bool online = !failed && d.is_object() && d.value("online", false);
                    if (online || (failed && !awaitingLogin)) peerStarting_ = false;
                    const bool was = peerOnline_.exchange(online);
                    if (online && !was) {
                        DICE_LOG_SUCCESS("OneBotV11「{}」协议端账号已在线。", this->name());
                        sendOneBotAction("get_login_info", json::object(), "login_info_retry");
                        refreshGroupList();
                    } else if (!online && was) {
                        DICE_LOG_WARN("OneBotV11「{}」协议端账号已离线，需要重新扫码登录。", this->name());
                    }
                } else if (echo == "login_info_retry") {
                    if (!failed && d.is_object()) {
                        identity_.observeLoginInfo(d);
                        observeLoginDisplayName(getLoginName(), getLoginId());
                        DICE_LOG_INFO("OneBotV11「{}」协议端已登录，账号 {}。", this->name(), getLoginId());
                        refreshGroupList();
                    } else if (managedPeer_) {
                        auto self = shared_from_this();
                        drogon::app().getLoop()->runAfter(kManagedLoginInfoRetrySec, [self]() {
                            if (self->stopping_ || !self->connected_ || !self->peerOnline_) return;
                            self->sendOneBotAction("get_login_info", json::object(), "login_info_retry");
                        });
                    }
                }
            }
            // Handle lifecycle events
            else if (j.contains("meta_event_type")) {
                auto meta = j["meta_event_type"].get<std::string>();
                if (meta == "lifecycle") {
                    DICE_LOG_DEBUG("OneBotV11「{}」收到生命周期事件：机器人账号 {}。", this->name(), getLoginId());
                } else if (meta == "heartbeat") {
                    const auto status = j.value("status", json::object());
                    const auto online = status.contains("online") && status["online"].is_boolean()
                        ? status["online"].get<bool>() ? "在线" : "离线" : "未提供在线状态";
                    const auto healthy = status.contains("good") && status["good"].is_boolean()
                        ? status["good"].get<bool>() ? "正常" : "异常" : "未提供健康状态";
                    DICE_LOG_TRACE("OneBotV11「{}」收到协议心跳：账号 {}，协议端 {}；上报间隔 {} 毫秒（0 表示未提供）。",
                        this->name(), online, healthy, j.value("interval", 0));
                    if ((status.contains("online") && status["online"].is_boolean() && !status["online"].get<bool>())
                        || (status.contains("good") && status["good"].is_boolean() && !status["good"].get<bool>())) {
                        if (managedPeer_ && peerStarting_ && !peerOnline_
                            && status.contains("online") && status["online"].is_boolean() && !status["online"].get<bool>()) return;
                        if (!heartbeatUnhealthy_.exchange(true)) DICE_LOG_WARN("OneBotV11「{}」协议心跳状态异常：账号 {}，协议端 {}；收发可能不可用，请检查协议端。", this->name(), online, healthy);
                    } else if (status.contains("online") && status["online"].is_boolean() && status["online"].get<bool>()
                        && status.value("good", true) && heartbeatUnhealthy_.exchange(false)) {
                        DICE_LOG_SUCCESS("OneBotV11「{}」协议心跳恢复正常，账号已在线。", this->name());
                    }
                }
                // Respond to heartbeat with .meta_event (some OneBot impls need this)
                // Heartbeat just confirms connection is alive — no action needed
            }
        } catch (const std::exception& e) {
            DICE_LOG_WARN("OneBotV11「{}」本次平台事件处理未完成：{}；连接服务仍继续处理后续事件。", this->name(), e.what());
        }
    }

    /// Parse a OneBot notice/request event into a BotEvent and dispatch it.
    void handlePlatformEvent(const json& j) {
        BotEvent ev;
        ev.platform = platform();
        ev.adapterId = id_;
        ev.selfId = jsonField(j, "self_id");
        ev.timestamp = j.value("time", (int64_t)0);
        ev.groupId = jsonField(j, "group_id");
        ev.userId = jsonField(j, "user_id");
        ev.operatorId = jsonField(j, "operator_id");
        ev.comment = j.value("comment", "");
        ev.flag = j.value("flag", "");
        ev.subType = j.value("sub_type", "");
        ev.extra = j;

        const std::string post = j.value("post_type", "");
        std::string label;
        if (post == "notice") {
            const std::string nt = j.value("notice_type", "");
            if (nt == "group_increase")      { ev.type = EventType::kGroupIncrease; label = "入群"; }
            else if (nt == "group_decrease") { ev.type = EventType::kGroupDecrease; label = "退群"; }
            else if (oneBotModerationEvent(ev, nt, j)) { label = nt == "group_ban" ? "群禁言状态变更" : "群管理员变更"; }
            else if (nt == "friend_add")     { ev.type = EventType::kFriendAdd;     label = "新好友"; }
            else if (nt == "notify" && j.value("sub_type", "") == "poke") {
                ev.type = EventType::kPoke;
                ev.userId = jsonField(j, "target_id");     // who was poked
                ev.operatorId = jsonField(j, "user_id");   // who poked
                label = "戳一戳";
            }
            else if (nt == "group_recall") {               // 群消息撤回
                ev.type = EventType::kGroupRecall;
                ev.extra["message_id"] = jsonField(j, "message_id");
                label = "撤回";
            }
            else if (nt == "group_upload") {               // 群文件上传
                ev.type = EventType::kGroupUpload;
                json f = j.contains("file") && j["file"].is_object() ? j["file"] : json::object();
                ev.extra["file"] = json{{"id", jsonField(f, "id")}, {"name", f.value("name", std::string())},
                                        {"size", jsonField(f, "size")}, {"busid", jsonField(f, "busid")}};
                label = "\xe7\xbe\xa4\xe6\x96\x87\xe4\xbb\xb6";   // 群文件
            }
            else if (oneBotFriendRecallEvent(ev, nt, j)) { label = "好友撤回"; }
            else if (oneBotEssenceEvent(ev, nt, j)) { label = "群精华"; }
            else if (oneBotNotifyHonorOrTitle(ev, nt, j)) {
                label = ev.type == EventType::kGroupTitle ? "群头衔变更" : "群荣誉";
            } else { ev.type = EventType::kOther; }
        } else { // request
            const std::string rt = j.value("request_type", "");
            if (rt == "friend")     { ev.type = EventType::kFriendRequest; label = "加好友请求"; }
            else if (rt == "group") { ev.type = EventType::kGroupRequest;  label = "加群请求"; }
            else { ev.type = EventType::kOther; }
        }
        if (ev.type == EventType::kOther) return;   // nothing we act on

        if (ev.type == EventType::kGroupAdmin || ev.type == EventType::kGroupDecrease || ev.type == EventType::kGroupIncrease) {
            std::lock_guard<std::mutex> lk(dataMutex_);
            if (ev.type == EventType::kGroupAdmin) roleCache_.adminChanged(ev.groupId, ev.userId, ev.subType);
            else {
                ev.memberIsRobot = onebot_members::membershipRobotFlag(memberSnapshots_, ev.groupId, ev.userId, j,
                    ev.type == EventType::kGroupIncrease);
                if (ev.type == EventType::kGroupDecrease) roleCache_.forget(ev.groupId, ev.userId);
            }
        }

        // 群名未知 → 异步反查补齐缓存，供本群后续通知显示「名(号)」。
        if (!ev.groupId.empty()) {
            bool known;
            {
                std::lock_guard<std::mutex> lk(dataMutex_);
                auto it = groupNames_.find(ev.groupId);
                known = it != groupNames_.end() && !it->second.empty() && it->second != ev.groupId;
            }
            if (!known) requestGroupInfo(ev.groupId);
        }

        if (!s_rawEventLog.load() && !label.empty()) {
            std::string where = ev.groupId.empty() ? std::string("私聊")
                                                   : "群 " + getGroupName(ev.groupId) + "(" + ev.groupId + ")";
            DICE_LOG_INFO("\xe4\xba\x8b\xe4\xbb\xb6 [{}] {} user={}", where, label, ev.userId);  // 事件
        }
        for (auto& cb : eventCallbacks_) cb(ev);
    }

    /// Read a JSON field as a string whether it's stored as string or number.
    /// OneBot implementations are inconsistent about id/qq field types.
    static std::string jsonField(const json& j, const char* key) {
        if (!j.contains(key) || j[key].is_null()) return "";
        const auto& v = j[key];
        if (v.is_string())           return v.get<std::string>();
        if (v.is_number_integer())   return std::to_string(v.get<int64_t>());
        if (v.is_number_unsigned())  return std::to_string(v.get<uint64_t>());
        if (v.is_number_float())     return std::to_string(v.get<long long>());
        return "";
    }

    static std::string chatStickerCode(const json& data) {
        auto url = jsonField(data, "url");
        if (url.empty()) url = jsonField(data, "file");
        if (url.starts_with("//")) url = "https:" + url;
        if (url.starts_with("https://") || url.starts_with("http://") ||
            url.starts_with("/api/chat/images/") || url.starts_with("base64://"))
            return "[CQ:image,file=" + cqEscape(url, true) + "]";
        auto id = jsonField(data, "emoji_id");
        if (id.size() == 32 && id.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) {
            std::transform(id.begin(), id.end(), id.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            return "[CQ:image,file=https://gxh.vip.qq.com/club/item/parcel/item/"
                + id.substr(0, 2) + "/" + id + "/raw300.gif]";
        }
        auto name = jsonField(data, "summary");
        if (name.empty()) name = jsonField(data, "name");
        return name.empty() ? "[表情]" : "[CQ:mface,summary=" + cqEscape(name, true) + "]";
    }

    /// CQ-code value unescape (commas/brackets/amp are escaped inside CQ codes).
    static std::string cqUnescape(std::string s) {
        auto rep = [&](const std::string& a, const std::string& b) {
            size_t p; while ((p = s.find(a)) != std::string::npos) s.replace(p, a.size(), b);
        };
        rep("&#44;", ","); rep("&#91;", "["); rep("&#93;", "]"); rep("&amp;", "&");
        return s;
    }

    static std::string cqEscape(const std::string& text, bool parameter) {
        std::string escaped;
        for (const char c : text) {
            if (c == '&') escaped += "&amp;";
            else if (c == '[') escaped += "&#91;";
            else if (c == ']') escaped += "&#93;";
            else if (c == ',' && parameter) escaped += "&#44;";
            else escaped += c;
        }
        return escaped;
    }

    static std::string serializeCQ(const json& segments) {
        std::string cq;
        for (const auto& segment : segments) {
            const auto type = segment.at("type").get<std::string>();
            const auto& data = segment.at("data");
            if (type == "text") {
                cq += cqEscape(data.at("text").get<std::string>(), false);
                continue;
            }
            cq += "[CQ:" + type;
            for (const auto& [key, value] : data.items()) {
                cq += "," + key + "=" + cqEscape(value.get<std::string>(), true);
            }
            cq += ']';
        }
        return cq;
    }

    /// Parse one bracket body into a OneBot segment, or null if not a known code.
    /// Supports the platform-neutral image code ([img,file=..],), CQ codes
    /// ([CQ:image,file=..]/[CQ:at,qq=..]/[CQ:face,id=..]/[CQ:music,...]) and compatible image
    /// codes ([图片:..]/[图:..]).
    static json parseCode(const std::string& inner, bool keepMentionName = false) {
        // 平台中立图片码：[img,file=<本地路径或URL>]
        if (inner.rfind("img,", 0) == 0) {
            std::string rest = inner.substr(4);
            size_t pos = 0;
            while (pos < rest.size()) {
                size_t nc = rest.find(',', pos);
                std::string pair = rest.substr(pos, nc == std::string::npos ? std::string::npos : nc - pos);
                size_t eq = pair.find('=');
                if (eq != std::string::npos && pair.substr(0, eq) == "file") {
                    std::string f = cqUnescape(pair.substr(eq + 1));
                    if (!f.empty()) return json{{"type", "image"}, {"data", json{{"file", f}}}};
                }
                if (nc == std::string::npos) break;
                pos = nc + 1;
            }
            return json(nullptr);
        }
        if (inner.rfind("CQ:", 0) == 0) {
            std::string body = inner.substr(3);
            size_t comma = body.find(',');
            std::string type = (comma == std::string::npos) ? body : body.substr(0, comma);
            std::map<std::string, std::string> kv;
            if (comma != std::string::npos) {
                std::string rest = body.substr(comma + 1);
                size_t pos = 0;
                while (pos < rest.size()) {
                    size_t nc = rest.find(',', pos);
                    std::string pair = rest.substr(pos, nc == std::string::npos ? std::string::npos : nc - pos);
                    size_t eq = pair.find('=');
                    if (eq != std::string::npos) kv[pair.substr(0, eq)] = cqUnescape(pair.substr(eq + 1));
                    if (nc == std::string::npos) break;
                    pos = nc + 1;
                }
            }
            if (type == "image") {
                std::string f = kv.count("file") ? kv["file"] : kv["url"];
                if (!f.empty()) return json{{"type", "image"}, {"data", json{{"file", f}}}};
            } else if (type == "at") {
                if (kv["qq"].empty()) return nullptr;
                json data = {{"qq", kv["qq"]}};
                if (keepMentionName && kv.contains("name")) data["name"] = kv["name"];
                return json{{"type", "at"}, {"data", std::move(data)}};
            } else if (type == "face") {
                if (!kv["id"].empty()) return json{{"type", "face"}, {"data", json{{"id", kv["id"]}}}};
            } else if (type == "music") {
                // Lua 点歌插件通常直接返回 CQ 音乐码。OneBot 数组消息必须把它
                // 转成 music segment；否则整段 CQ 文本会作为普通文本显示。
                json data = json::object();
                for (const auto& [key, value] : kv) data[key] = value;
                return json{{"type", "music"}, {"data", std::move(data)}};
            }
            return json(nullptr);
        }
        // 兼容图片占位符：[图片:X] / [图:X]
        const std::string p1 = "\xe5\x9b\xbe\xe7\x89\x87:";  // 图片:
        const std::string p2 = "\xe5\x9b\xbe:";              // 图:
        if (inner.rfind(p1, 0) == 0 && inner.size() > p1.size())
            return json{{"type", "image"}, {"data", json{{"file", inner.substr(p1.size())}}}};
        if (inner.rfind(p2, 0) == 0 && inner.size() > p2.size())
            return json{{"type", "image"}, {"data", json{{"file", inner.substr(p2.size())}}}};
        return json(nullptr);
    }

    /// Build a OneBot message array from text that may embed image/at/face/music codes
    /// (CQ codes or compatible placeholders). Plain runs become text segments; unknown
    /// bracket codes are kept as literal text.
    json buildSegments(const std::string& text) const {
        json arr = json::array();
        std::string buf;
        auto flush = [&]() { if (!buf.empty()) { arr.push_back(json{{"type", "text"}, {"data", json{{"text", buf}}}}); buf.clear(); } };
        for (size_t i = 0; i < text.size();) {
            if (text[i] == '[') {
                size_t end = text.find(']', i);
                if (end != std::string::npos) {
                    json seg = parseCode(text.substr(i + 1, end - i - 1));
                    if (!seg.is_null()) {
                        // 图片按「图片发送方式」配置转换。内置登录同机，优先绝对
                        // 本地路径（不要 file:///）；外置 OneBot 默认 base64:// 或 http://…/api/assets/。
                        if (seg.value("type", "") == "image") {
                            auto resolved = imgsend::resolve(
                                seg["data"].value("file", ""), platform(), id(), managedPeer_);
                            if (resolved.empty()) { i = end + 1; continue; }
                            seg["data"]["file"] = std::move(resolved);
                        }
                        flush(); arr.push_back(seg); i = end + 1; continue;
                    }
                }
            }
            buf += text[i++];
        }
        flush();
        if (arr.empty()) arr.push_back(json{{"type", "text"}, {"data", json{{"text", ""}}}});
        return arr;
    }

    /// 字符串格式发送前的归一化——平台中立 [img,file=..] 转成 CQ 图片码，
    /// [CQ:image,..] 的本地资产引用按「图片发送方式」重解析；其余码原样保留
    /// （[CQ:poke] 等仍由平台解析）。
    std::string normalizeCQText(const std::string& text) const {
        std::string out; out.reserve(text.size());
        for (size_t i = 0; i < text.size();) {
            if (text[i] == '[' && (text.compare(i, 5, "[img,") == 0 || text.compare(i, 9, "[CQ:image") == 0)) {
                size_t end = text.find(']', i);
                if (end != std::string::npos) {
                    json seg = parseCode(text.substr(i + 1, end - i - 1));
                    if (seg.is_object() && seg.value("type", "") == "image") {
                        auto resolved = imgsend::resolve(
                            seg["data"].value("file", ""), platform(), id(), managedPeer_);
                        if (!resolved.empty())
                            out += "[CQ:image,file=" + cqEscape(resolved, true) + "]";
                        i = end + 1;
                        continue;
                    }
                }
            }
            out += text[i++];
        }
        return out;
    }

    /// 摘掉正文开头至多 @p count 个「@xxx」（连同其后的空白）。昵称里带空格的认不全，
    /// 那种情况下指令照旧认不出来——不会误删正文里别的内容。
    static std::string stripMentionEchoes(const std::string& text, std::size_t count) {
        const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
        std::size_t at = 0;
        for (std::size_t n = 0; n < count; ++n) {
            std::size_t start = at;
            while (start < text.size() && blank(text[start])) ++start;
            if (start >= text.size() || text[start] != '@') break;
            std::size_t end = start + 1;
            while (end < text.size() && !blank(text[end])) ++end;
            at = end;
        }
        while (at < text.size() && blank(text[at])) ++at;
        return text.substr(at);
    }

    /// Strip CQ codes for clean command text, AND collect any [CQ:at,qq=..]
    /// targets into @p atList. Used for string-format messages (array format
    /// extracts @ inline). qq="all" represents @全体成员.
    static std::string stripCQCollectAt(const std::string& raw, Message& msg) {
        std::string result;
        result.reserve(raw.size());
        for (size_t i = 0; i < raw.size();) {
            if (raw[i] == '[' && raw.compare(i, 4, "[CQ:") == 0) {
                size_t end = raw.find(']', i);
                if (end != std::string::npos) {
                    json seg = parseCode(raw.substr(i + 1, end - i - 1), true);
                    if (seg.is_object() && seg.value("type", "") == "at") {
                        std::string qq = jsonField(seg["data"], "qq");
                        msg.addMention(qq, jsonField(seg["data"], "name"));
                    }
                    i = end + 1;
                    continue;   // drop the CQ code from the clean text
                }
            }
            result += raw[i++];
        }
        return result;
    }

    /// Convert a CQ-coded string into a human-readable form, preserving the
    /// ORIGINAL order of text and codes. Images/faces/etc. become bracketed
    /// labels ([图片]/[表情]/...) and @ becomes @<qq>. Used for log/transcript
    /// display so users see something meaningful instead of raw CQ codes.
    static std::string cqToDisplay(const std::string& raw) {
        std::string result;
        result.reserve(raw.size());
        for (size_t i = 0; i < raw.size();) {
            if (raw[i] == '[' && raw.compare(i, 4, "[CQ:") == 0) {
                size_t end = raw.find(']', i);
                if (end != std::string::npos) {
                    json seg = parseCode(raw.substr(i + 1, end - i - 1));
                    if (seg.is_object()) result += segToDisplay(seg.value("type", ""), seg["data"]);
                    i = end + 1;
                    continue;
                }
            }
            // Unescape OneBot CQ entities back to literals for readability.
            if (raw.compare(i, 4, "&#91;") == 0) { result += '['; i += 5; continue; }
            if (raw.compare(i, 4, "&#93;") == 0) { result += ']'; i += 5; continue; }
            if (raw.compare(i, 5, "&amp;") == 0) { result += '&'; i += 5; continue; }
            result += raw[i++];
        }
        return result;
    }

    /// Map one segment (type + data) to its human-readable label.
    static std::string segToDisplay(const std::string& type, const json& data) {
        if (type == "text") return data.value("text", "");
        if (type == "at") {
            std::string qq = jsonField(data, "qq");
            return qq == "all" ? "@全体成员" : ("@" + qq);
        }
        if (type == "image") return "[图片]";
        if (type == "face" || type == "sface" || type == "mface" || type == "marketface" || type == "bface") return "[表情]";
        if (type == "record") return "[语音]";
        if (type == "video") return "[视频]";
        if (type == "file") return "[文件]";
        if (type == "reply") return "[回复]";
        if (type == "forward") return "[合并转发]";
        if (type == "json" || type == "xml") return "[卡片]";
        if (type == "poke") return "[戳一戳]";
        if (type == "share") return "[分享]";
        if (type == "music") return "[音乐]";
        if (type == "dice") return "[骰子]";
        if (type == "rps") return "[猜拳]";
        return "[" + type + "]";
    }

    // ── 详细日志：把一条 OneBot 消息体渲染成可读内容（图片带 URL）──
    std::string describeMessageBody(const json& message) const {
        if (message.is_string()) return cqToDisplay(message.get<std::string>());
        if (!message.is_array()) return "";
        std::string out;
        for (const auto& seg : message) {
            if (!seg.is_object()) continue;
            const std::string type = seg.value("type", "");
            const json& data = seg.contains("data") && seg["data"].is_object() ? seg["data"] : json::object();
            if (type == "image") {
                std::string url = jsonField(data, "url");
                if (url.empty()) url = jsonField(data, "file");
                out += url.empty() ? "[图片]" : "[图片:" + url + "]";
            } else {
                out += segToDisplay(type, data);
            }
        }
        return out;
    }

    // ── 详细日志：把任意 OneBot 事件解释成一行可读文本（替换原来截断的
    // 原始 JSON 转储）。覆盖 消息 / 通知 / 请求 / 元事件(心跳/生命周期) / 接口响应。──
    std::string interpretEvent(const json& j) const {
        const std::string post = j.value("post_type", "");
        if (post == "message") {
            const std::string mt = j.value("message_type", "");
            std::string gid = jsonField(j, "group_id"), uid = jsonField(j, "user_id");
            std::string nick;
            if (j.contains("sender") && j["sender"].is_object()) {
                nick = j["sender"].value("card", "");
                if (nick.empty()) nick = j["sender"].value("nickname", "");
            }
            if (nick.empty()) nick = uid;
            std::string where = (mt == "private") ? std::string("\xe7\xa7\x81\xe8\x81\x8a")   // 私聊
                : "\xe7\xbe\xa4 " + getGroupName(gid) + "(" + gid + ")";                       // 群 名(id)
            std::string body = j.contains("message") ? describeMessageBody(j["message"]) : "";
            // 折叠换行，避免被仪表盘当成多条日志。
            std::string flat; flat.reserve(body.size());
            for (char ch : body) { if (ch == '\n') flat += "\xe2\x8f\x8e"; else if (ch != '\r') flat += ch; }
            return "\xe6\xb6\x88\xe6\x81\xaf [" + where + "] " + nick + "(" + uid + "): " + flat;  // 消息
        }
        if (post == "notice") {
            const std::string nt = j.value("notice_type", ""), sub = j.value("sub_type", "");
            std::string gid = jsonField(j, "group_id");
            std::string where = gid.empty() ? std::string("\xe7\xa7\x81\xe8\x81\x8a")
                : "\xe7\xbe\xa4 " + getGroupName(gid) + "(" + gid + ")";
            std::string desc = nt;
            if (nt == "group_increase")      desc = "\xe5\x85\xa5\xe7\xbe\xa4";                  // 入群
            else if (nt == "group_decrease") desc = "\xe9\x80\x80\xe7\xbe\xa4";                  // 退群
            else if (nt == "friend_add")     desc = "\xe6\x96\xb0\xe5\xa5\xbd\xe5\x8f\x8b";      // 新好友
            else if (nt == "group_recall" || nt == "friend_recall") desc = "\xe6\x92\xa4\xe5\x9b\x9e";  // 撤回
            else if (nt == "group_ban")      desc = (sub == "lift_ban") ? "\xe8\xa7\xa3\xe7\xa6\x81" : "\xe7\xa6\x81\xe8\xa8\x80";  // 解禁/禁言
            else if (nt == "notify" && sub == "poke") desc = "\xe6\x88\xb3\xe4\xb8\x80\xe6\x88\xb3";    // 戳一戳
            else if (nt == "notify" && sub == "title") desc = "\xe7\xbe\xa4\xe5\xa4\xb4\xe8\xa1\x94";  // 群头衔
            else if (nt == "notify" && sub == "honor") desc = "\xe7\xbe\xa4\xe8\x8d\xa3\xe8\xaa\x89";  // 群荣誉
            else if (nt == "essence") desc = "\xe7\xbe\xa4\xe7\xb2\xbe\xe5\x8d\x8e";                  // 群精华
            std::string op = jsonField(j, "operator_id");
            return "\xe9\x80\x9a\xe7\x9f\xa5 [" + where + "] " + desc + " user=" + jsonField(j, "user_id")  // 通知
                 + (op.empty() ? "" : " op=" + op);
        }
        if (post == "request") {
            const std::string rt = j.value("request_type", "");
            std::string desc = rt == "friend" ? "\xe5\x8a\xa0\xe5\xa5\xbd\xe5\x8f\x8b\xe8\xaf\xb7\xe6\xb1\x82"   // 加好友请求
                             : rt == "group"  ? "\xe5\x8a\xa0\xe7\xbe\xa4\xe8\xaf\xb7\xe6\xb1\x82"               // 加群请求
                             : rt;
            return "\xe8\xaf\xb7\xe6\xb1\x82 " + desc + " user=" + jsonField(j, "user_id")       // 请求
                 + " \xe9\xaa\x8c\xe8\xaf\x81='" + j.value("comment", std::string()) + "'";       // 验证
        }
        if (post == "meta_event") {
            const std::string me = j.value("meta_event_type", "");
            if (me == "heartbeat") return "\xe5\xbf\x83\xe8\xb7\xb3";                              // 心跳
            if (me == "lifecycle") return "\xe7\x94\x9f\xe5\x91\xbd\xe5\x91\xa8\xe6\x9c\x9f self=" + jsonField(j, "self_id");  // 生命周期
            return "\xe5\x85\x83\xe4\xba\x8b\xe4\xbb\xb6 " + me;                                   // 元事件
        }
        if (j.contains("echo")) {
            std::string echo = j["echo"].is_string() ? j["echo"].get<std::string>() : "";
            std::string status = j.value("status", std::string("?"));
            std::string extra;
            if (j.contains("data") && !j["data"].is_null()) {
                const json& d = j["data"];
                if (d.is_array()) extra = " " + std::to_string(d.size()) + "\xe9\xa1\xb9";          // N项
                else if (d.is_object()) extra = " 1\xe9\xa1\xb9";
            }
            return "\xe6\x8e\xa5\xe5\x8f\xa3\xe5\x93\x8d\xe5\xba\x94 echo='" + echo + "' " + status + extra;  // 接口响应
        }
        return "\xe4\xba\x8b\xe4\xbb\xb6 " + (post.empty() ? std::string("?") : post);             // 事件
    }

    /// Strip CQ codes from text to get clean content for command matching
    static std::string stripCQ(const std::string& raw) {
        std::string result;
        result.reserve(raw.size());
        bool inCQ = false;
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '[' && i + 1 < raw.size() && raw[i + 1] == 'C' && raw.substr(i, 4) == "[CQ:") {
                inCQ = true;
                continue;
            }
            if (inCQ && raw[i] == ']') {
                inCQ = false;
                continue;
            }
            if (!inCQ) result += raw[i];
        }
        return result;
    }

    static int64_t parseId(const std::string& id) {
        try { return std::stoll(identity::BindingStore::rawQQ(id)); } catch (...) { return 0; }
    }

    // ─── State ───────────────────────────────────────────────

    std::string id_;
    std::string endpoint_;
    std::string accessToken_;
    std::string mode_{"forward_ws"};  // forward_ws | reverse_ws | http
    bool loopbackOnly_ = false;
    bool requireToken_ = false;
    std::string wsPath_{"/"};
    bool managedPeer_ = false;
    //: 托管协议端报告的 QQ 在线状态（get_status 的 online）
    std::atomic<bool> peerOnline_{false};
    std::atomic<bool> openopqPeer_{false};
    std::atomic<bool> peerStarting_{false};
    std::atomic<std::uint64_t> peerPollGeneration_{0};
    static constexpr double kManagedStatusOfflineSec = 5.0;
    static constexpr double kManagedStatusOnlineSec = 15.0;
    static constexpr double kManagedReconnectDelaySec = 3.0;
    static constexpr double kManagedLoginInfoRetrySec = 5.0;

    OneBotAccountIdentity identity_;
    std::atomic<bool> connected_{false};
    std::atomic<bool> stopping_{false};
    std::string lastError_;

    // reconnect backoff state
    std::atomic<int>  reconnectAttempts_{0};   // consecutive failed reconnects since last success
    std::atomic<bool> timedOut_{false};        // true once auto-reconnect is paused (status "timeout")
    // stability timer — only reset reconnectAttempts_ after stable connection
    static constexpr double kStableAfterSec = 30.0;   // seconds before resetting reconnectAttempts_
    std::shared_ptr<trantor::TimerId> stabilityTimer_;

    static constexpr double kReconnectDelaySec     = 5.0;   // attempts 1..10
    static constexpr double kSlowReconnectDelaySec = 60.0;  // attempts 11..20
    static constexpr int    kFastRetryAttempts     = 10;    // > this → 1-min interval
    static constexpr int    kPauseAfterAttempts    = 20;    // > this → pause (timeout)

    drogon::WebSocketClientPtr wsClient_;
    // Reverse-WS server
    std::shared_ptr<trantor::TcpServer> tcpServer_;
    std::shared_ptr<trantor::EventLoopThread> revLoop_; // dedicated event loop for reverse WS
    std::mutex revConnMutex_;
    trantor::TcpConnectionPtr revConn_; // the active OneBot client connection
    std::string revBuffer_; // persistent accumulator for incoming bytes (frame reassembly)
    std::string revFrag_;   // reassembled payload across fragmented (FIN=0) frames
    std::vector<MessageCallback> messageCallbacks_;
    std::vector<EventCallback> eventCallbacks_;
    std::mutex outgoingCallbackMutex_;
    std::vector<MessageCallback> outgoingCallbacks_;
    OutgoingTracker tracker_;
    std::atomic<bool> trackerSweepStarted_{false};
    std::map<std::string, std::string> groupNames_;
    std::mutex groupLeaveMutex_;
    uint64_t groupLeaveGeneration_ = 0;
    std::chrono::steady_clock::time_point nextGroupLeaveAt_{};
    std::atomic<uint64_t> echoSeq_{0};
    std::atomic<bool> refreshTimerStarted_{false};  // 1-min group-name refresh guard

    // Caches for web group-management (filled from get_group_list / member APIs).
    mutable std::mutex dataMutex_;
    std::mutex outboundLogMutex_;
    std::map<std::string, OutboundAttempt> pendingOutboundLogs_;
    std::mutex panelReplyMutex_;
    std::map<std::string, PanelActionCallback> pendingPanelReplies_;
    std::atomic<bool> heartbeatUnhealthy_{false};
    std::map<std::string, std::string> groupList_;   // joined groups: gid -> name
    std::set<std::string> ginfoInflight_;            // get_group_info 反查去重（gid 在查中）
    std::map<std::string, int> groupCount_;          // gid -> member count
    int friendCount_ = -1;                            // 好友数量（-1=未知/未同步）
    std::vector<std::string> friendList_;             // 好友 uid 列表（flist 同步）
    std::unordered_map<std::string,std::string> friendNames_;
    //: 托管协议端：在消息里见过的 QQ 昵称，给缺昵称的私聊用。满了整表清空重记，不做淘汰排序
    std::unordered_map<std::string,std::string> seenNicknames_;
    static constexpr std::size_t kSeenNicknameLimit = 20000;
    std::map<std::string, std::string> selfRole_;    // gid -> owner|admin|member
    std::map<std::string, json> memberLists_;        // gid -> members array
    std::map<std::string, onebot_members::Snapshot> memberSnapshots_;
    onebot_members::RoleCache roleCache_;             // 群成员身份，十分钟内有效
    static constexpr auto kRoleRefreshInterval = std::chrono::seconds(20);
    std::map<std::string, std::chrono::steady_clock::time_point> roleRefreshAt_;  // 定向查角色限频
    std::map<std::string, std::chrono::steady_clock::time_point> selfRoleMissingAt_;  // gid -> 查自身角色失败时间

    /// Recently confirmed role for one member; empty when unknown or out of date.
    std::string memberRole(const std::string& groupId, const std::string& userId) const {
        std::lock_guard<std::mutex> lk(dataMutex_);
        return roleCache_.get(groupId, userId);
    }

    // Pending group-file uploads awaiting a possible base64 fallback. Keyed by the
    // echo of the local-path attempt; if that fails we resend the content as
    // base64:// (cross-container/cross-device, no shared filesystem needed).
    struct PendingUpload { std::string groupId, name, content; };
    std::map<std::string, PendingUpload> pendingUploads_;  // guarded by dataMutex_
    struct PendingImageSend { std::string action; json params; };
    std::map<std::string, PendingImageSend> pendingImageSends_;  // guarded by dataMutex_

    // 同步调用（invokeAction）等待中的 promise（echo → promise）。
    mutable std::mutex invokeMutex_;
    std::map<std::string, std::shared_ptr<std::promise<json>>> pendingInvokes_;
};

} // namespace dice
