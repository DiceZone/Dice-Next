#pragma once
// ─── Dice!Next v3.0.0 — Adapter Plugin Interface ─────────────
// Protocol-agnostic abstract interface for chat platform adapters.
// Replace the old DD:: namespace (hardcoded QQAPI) with a
// plugin-based architecture — OneBot v11, Milky, Discord, Kook, etc.
#include "../common/content_format.h"
#include "../common/presentation_style.h"

#include <string>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include <utility>
#include <atomic>
#include <nlohmann/json.hpp>

namespace dice {

class Database;
namespace qq_rich { struct Card; } // Opaque QQ-only presentation; generic adapters never render it.
struct PreparedOutput;

using json = nlohmann::json;

/// Platform transports must never drop a whole event because a plugin or an
/// error path supplied malformed UTF-8. Valid text is unchanged; malformed
/// units are replaced with U+FFFD at the final JSON boundary.
inline std::string dumpJsonUtf8Safe(const json& value) {
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

// ═══════════════════════════════════════════════════════════════
// Message Envelope — platform-agnostic message representation
// ═══════════════════════════════════════════════════════════════

enum class MessageType {
    kPrivate,   // 私聊
    kGroup,     // 群聊
    kChannel,   // 频道/子频道 (Discord/Kook)
};

struct Message {
    std::string id;           // 消息唯一ID
    std::string platform;     // 来源平台（"onebot_v11" / "discord" ...），用于 i18n 语言解析
    std::string content;      // 纯文本内容（已去除CQ码和@后的文本，用于指令解析）
    std::string rawContent;   // 原始消息（含平台特定格式，CQ码原样：[CQ:image,..]）
    std::string displayContent; // 给人看的可读形式（按原顺序：文字/@xxx/[图片]/[表情]/[语音]），用于日志/转录/模拟聊天
    std::string senderId;     // 发送者ID
    std::string senderName;   // 发送者昵称
    std::string targetId;     // 目标（群号/频道号/私聊对方QQ）
    std::string selfId;       // 接收此消息的机器人自身账号（用于多骰娘群指定账号）
    std::string adapterId;    // 接收此消息的适配器 id（用于回执/退群等平台操作定位适配器）
    std::vector<std::string> atList;  // 被@的账号列表（"all" 表示@全体），用于账号定向
    MessageType type = MessageType::kGroup;
    int64_t timestamp = 0;
    bool fromSelf = false;    // 本消息由骰娘账号自身发出（post_type=message_sent，自控开关开启时才进管线）
    bool recordOnly = false;  // 只记入聊天窗口、不进指令管线：自响应关闭时骰娘账号在其他客户端发的消息
    json extra;               // 平台特定附加数据（CQ码、附件等）

    void addMention(const std::string& user, const std::string& name) {
        if (user.empty()) return;
        atList.push_back(user);
        if (!name.empty() && user != "all") extra["atNames"][user] = name;
    }

    // Outbound-only structured presentation; never deserialized from gateway data.
    std::shared_ptr<const qq_rich::Card> qqRichReply;
    // Official QQ cannot set a group card. When the sender has an active .sn
    // card, this is the plain text placed above the outgoing reply.
    std::string snBanner;
    std::string snBannerStyle = "small_red"; // Scoped setting captured before asynchronous sends/retries.
    std::string snBannerTemplate = "> {sn}";
    std::string snBannerColor = "#E5484D";    // 「彩色文字」预设的颜色（#RRGGBB）
    std::vector<presentation::Action> presentationActions;
    bool forcePlainText = false; // Outbound conversation preference, captured before async work.
    bool textPreferenceCaptured = false;
    // Outbound-only immutable logging context; copied through HTTP/media retries.
    // Never deserialize these fields from an inbound platform payload.
    std::shared_ptr<const PreparedOutput> logOutput;
    size_t logPart = 0, logParts = 0;
    std::string logMediaSummary;
    // Outbound QQ official: leftover text from the same message, sent as
    // msg_type=7 content with the first image (图文混排). Empty means a
    // zero-width placeholder; mixed send is retried as image+text if it fails.
    std::string mediaCaption;
};

// ═══════════════════════════════════════════════════════════════
// Event Envelope — non-message platform events (notice / request),
// abstracted so the engine / custom-reply / plugins can react to them
// uniformly regardless of platform.
// ═══════════════════════════════════════════════════════════════

enum class EventType {
    kGroupIncrease,   // 有人入群（含机器人自己入群）
    kGroupDecrease,   // 有人退群/被踢
    kFriendAdd,       // 被添加为好友（已通过）
    kFriendRequest,   // 收到加好友请求（待处理）
    kGroupRequest,    // 收到加群/邀请请求（待处理）
    kPoke,            // 戳一戳
    kGroupRecall,     // 群消息撤回（extra.message_id = 被撤回消息）
    kGroupHistory,    // 历史消息拉取结果（extra.messages = OneBot 消息数组）
    kGroupUpload,     // 群文件上传（extra.file = {id,name,size,busid}）
    kGroupBan,        // 群禁言／解除禁言（含全体禁言；extra.duration 为秒）
    kGroupAdmin,      // 群管理员设置／取消
    kFriendRecall,    // 好友／私聊撤回（extra.message_id）
    kGroupTitle,      // 群专属头衔变更（extra.title）
    kGroupHonor,      // 群荣誉（龙王等；extra.honor_type）
    kEssence,         // 群精华消息设置／取消（extra.message_id）
    kOther,
};

struct BotEvent {
    EventType type = EventType::kOther;
    std::string platform;     // 来源平台
    std::string adapterId;    // 接收此事件的适配器 id
    std::string selfId;       // 机器人自身账号
    std::string groupId;      // 群事件的群号（私聊/好友事件为空）
    std::string userId;       // 事件主体用户（入群者/请求者/新好友/被戳者）
    std::string operatorId;   // 触发者（邀请人/操作者/戳人者）
    std::string comment;      // 请求验证信息
    std::string flag;         // 请求标识（用于同意/拒绝）
    std::string subType;      // 请求子类型（add 申请 / invite 邀请）
    int64_t timestamp = 0;
    json extra;               // 平台原始事件
    // QQ 群成员资料里的 is_robot，描述事件主体而非操作者。未上报时不能当作 false。
    std::optional<bool> memberIsRobot;
};

// Poke's subject is the recipient; plugin/user-policy context needs the actor.
// Other notices keep their subject (e.g. the member who left, not the kicker).
inline const std::string& eventTriggerUserId(const BotEvent& event) {
    return event.type == EventType::kPoke && !event.operatorId.empty() ? event.operatorId : event.userId;
}

/// Invitation permissions are account/transport scoped, not display-name or
/// public-identity scoped. Keep the original operator when storing an inviter.
inline std::string eventInviterId(const BotEvent& event) {
    if (event.platform == "qq_official" && event.extra.is_object()) {
        const auto it = event.extra.find("__identity_native_operator");
        if (it != event.extra.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) return it->get<std::string>();
    }
    return event.operatorId;
}

// ═══════════════════════════════════════════════════════════════
// Abstract Adapter Interface
// ═══════════════════════════════════════════════════════════════

class IAdapter {
public:
    explicit IAdapter(std::string displayName = {}) : displayName_(std::move(displayName)) {}
    virtual ~IAdapter() = default;
    // Installed before registration; direct/plugin sends resolve their destination too.
    std::function<bool(const Message&)> plainTextResolver;
    bool forcePlainTextFor(const Message& message) const {
        if (message.textPreferenceCaptured || message.forcePlainText) return message.forcePlainText;
        if (!plainTextResolver) return false;
        Message context = message;
        context.adapterId = id();
        context.platform = platform();
        return plainTextResolver(context);
    }

    static void setPresentationStyle(PresentationStyle style) noexcept {
        presentationStyle_.store(static_cast<int>(style));
    }
    static PresentationStyle presentationStyle() noexcept {
        return static_cast<PresentationStyle>(presentationStyle_.load());
    }
    // Backward-compatible API for plugins and old tests. "card" now means the
    // standard Markdown profile; visual is an independent third profile.
    static void setCardMessageMode(bool enabled) noexcept {
        setPresentationStyle(enabled ? PresentationStyle::kStandard : PresentationStyle::kTraditional);
    }
    static bool cardMessageMode() noexcept { return presentationStyle() != PresentationStyle::kTraditional; }
    static int parseFormatOverride(const std::string& v) {
        if (v == "traditional") return static_cast<int>(PresentationStyle::kTraditional);
        if (v == "standard" || v == "card") return static_cast<int>(PresentationStyle::kStandard);
        if (v == "visual") return static_cast<int>(PresentationStyle::kVisual);
        return -1;
    }
    // Kept for source compatibility with older plugins; new code resolves the
    // full three-state profile through effectivePresentationStyle().
    static bool resolveCardMessageMode(bool globalEnabled, int scopedMode) noexcept {
        return scopedMode < 0 ? globalEnabled : scopedMode > 0;
    }
    /// 每个适配器可单独覆盖出站消息形式（-1=跟随全局，0/1/2=传统/标准/视觉）。
    void setMessageFormatOverride(int mode) noexcept { messageFormatOverride_.store(mode); }
    PresentationStyle effectivePresentationStyle() const noexcept {
        const int scoped = messageFormatOverride_.load();
        return scoped < 0 ? presentationStyle() : static_cast<PresentationStyle>(scoped);
    }
    bool effectiveCardMode() const noexcept {
        return effectivePresentationStyle() != PresentationStyle::kTraditional;
    }

    /// Preferred format for a reply generated for this adapter. The core uses
    /// this before interpolation so Markdown templates can select their cached
    /// traditional-text variant instead of being parsed once per segment.
    virtual ContentFormat preferredReplyFormat(const Message&) const noexcept {
        return ContentFormat::kPlainText;
    }

    /// Unique adapter identifier (e.g. "onebot-v11-1")
    virtual std::string id() const = 0;

    /// Human-readable name (e.g. "我的QQ机器人")
    virtual std::string name() const {
        std::lock_guard lock(nameMutex_);
        return displayName_.empty() ? loginDisplayName_ : displayName_;
    }
    void setDisplayName(std::string value) {
        std::lock_guard lock(nameMutex_);
        displayName_ = std::move(value);
    }
    // Only authenticated account/profile responses may supply an automatic name.
    void observeLoginDisplayName(const std::string& username, const std::string& botId) {
        const auto nick = trimName(username);
        const auto candidate = nick.empty() ? trimName(botId) : nick;
        if (candidate.empty()) return;
        std::lock_guard lock(nameMutex_);
        loginDisplayName_ = candidate;
    }
    std::string pendingLoginDisplayName() const {
        std::lock_guard lock(nameMutex_);
        return displayName_.empty() ? loginDisplayName_ : std::string();
    }
    void acceptLoginDisplayName(const std::string& saved) {
        std::lock_guard lock(nameMutex_);
        if (displayName_.empty()) displayName_ = saved;
    }

    /// Platform name (e.g. "onebot_v11", "discord", "kook", "milky")
    virtual std::string platform() const = 0;

    /// Adapter version string
    virtual std::string version() const = 0;

    // ─── Lifecycle ───────────────────────────────────────────

    /// Configure the adapter from JSON (endpoint, token, etc.)
    virtual bool configure(const json& config) = 0;

    /// Connect to the platform
    virtual bool start() = 0;

    /// Disconnect gracefully
    virtual void stop() = 0;

    /// Whether currently connected
    virtual bool isConnected() const = 0;

    /// Last error message
    virtual std::string lastError() const = 0;

    /// fine-grained connection state for the web UI.
    /// Default just maps isConnected()→"connected"/"disconnected"; adapters with a
    /// reconnect backoff (e.g. OneBot) also report "timeout" when retries are paused.
    virtual std::string connectionStatus() const { return isConnected() ? "connected" : "disconnected"; }

    /// manually resume a paused/timed-out connection (resets backoff). Default = start().
    virtual void resumeConnection() { start(); }

    // ─── Messaging ───────────────────────────────────────────

    /// Send a message to the platform
    virtual void sendMessage(const Message& msg) = 0;

    virtual bool supportsMessageLike() const { return false; }
    virtual bool supportsMessageReply() const { return false; }
    virtual bool likeMessage(const Message&) { return false; }

    /// Reply to a specific message (platform-specific quoting)
    virtual void sendReply(const Message& original, const std::string& replyText) = 0;
    /// Format-aware path used by the core reply pipeline. Existing plugin and
    /// adapter calls remain plain text through sendReply for compatibility.
    virtual void sendReplyFormatted(const Message& original, const std::string& replyText,
                                    ContentFormat /*format*/) {
        sendReply(original, replyText);
    }

    // ─── Event Callbacks ─────────────────────────────────────

    /// Called when a new message arrives from the platform.
    /// The Dice engine should register its handler here.
    using MessageCallback = std::function<void(const Message&)>;
    virtual void onMessage(MessageCallback cb) = 0;

    /// Called when a non-message event (notice/request) arrives. Default no-op
    /// so adapters that don't surface events still compile.
    using EventCallback = std::function<void(const BotEvent&)>;
    virtual void onEvent(EventCallback /*cb*/) {}

    /// Messages this program sent that the platform has confirmed, for the
    /// chat window (fromSelf = true). Only adapters whose recordsOutgoing() is
    /// true report them; for the others the callers record what they send.
    virtual void onOutgoing(MessageCallback /*cb*/) {}
    virtual bool recordsOutgoing() const { return false; }

    /// Approve/deny a pending friend request (by its flag). Default no-op.
    virtual void setFriendRequest(const std::string& /*flag*/, bool /*approve*/,
                                  const std::string& /*remark*/ = "") {}
    /// Approve/deny a pending group join/invite request. Default no-op.
    virtual void setGroupRequest(const std::string& /*flag*/, const std::string& /*subType*/,
                                 bool /*approve*/, const std::string& /*reason*/ = "") {}

    // ─── Platform Operations ─────────────────────────────────

    /// Get current login identity
    virtual std::string getLoginId() const = 0;
    virtual std::string getLoginName() const = 0;

    /// Bind persistent adapter caches to the managed database (never a global
    /// pointer whose lifetime may belong to another instance).
    virtual void attachDatabase(Database&) {}
    /// Best known platform nickname; no invented fallback or synchronous I/O.
    virtual std::string getUserName(const std::string&, const std::string& = {}) const { return {}; }
    /// Cache-only variants for template expansion. Adapters whose ordinary
    /// getters schedule background refreshes must override these.
    virtual std::string cachedUserName(const std::string& user, const std::string& group = {}) const {
        return getUserName(user, group);
    }
    virtual std::string cachedGroupName(const std::string& group) const { return getGroupName(group); }

    /// Group management
    virtual std::string getGroupName(const std::string& groupId) const = 0;
    virtual std::vector<std::string> getGroupMemberList(const std::string& groupId) const = 0;
    virtual bool isGroupAdmin(const std::string& groupId, const std::string& userId) const = 0;
    virtual bool isGroupOwner(const std::string& groupId, const std::string& userId) const = 0;

    /// Group operations
    virtual void setGroupKick(const std::string& groupId, const std::string& userId) = 0;
    virtual void setGroupBan(const std::string& groupId, const std::string& userId, int durationSec) = 0;

    /// Leave a group (.dismiss). Default no-op for platforms that don't support it.
    virtual bool supportsGroupLeave() const { return false; }
    virtual void leaveGroup(const std::string& /*groupId*/) {}

    /// Set a member's group card / nickname (web group-management). For the bot's
    /// own card pass userId = getLoginId(). Default no-op.
    virtual void setGroupCard(const std::string& /*groupId*/, const std::string& /*userId*/,
                              const std::string& /*card*/) {}

    /// Set the group's name/title (web group-management). Default no-op.
    virtual void setGroupName(const std::string& /*groupId*/, const std::string& /*name*/) {}

    /// Grant a member a special title (group-owner only). Default no-op.
    virtual void setGroupSpecialTitle(const std::string& /*groupId*/, const std::string& /*userId*/,
                                      const std::string& /*title*/) {}

    /// Joined-group list (id, name) cached from the platform. Default empty.
    virtual std::vector<std::pair<std::string, std::string>> getGroupList() const { return {}; }

    /// number of QQ friends the bot has (-1 = unknown / not synced yet). Default -1.
    virtual int getFriendCount() const { return -1; }

    /// ask the platform (e.g. NapCat get_group_msg_history) for recent group
    /// history. Result arrives asynchronously as a kGroupHistory event. Default no-op.
    virtual void requestGroupHistory(const std::string& /*groupId*/, int /*count*/) {}

    /// poke a group member (NapCat group_poke / 戳一戳). Default no-op.
    virtual void sendGroupPoke(const std::string& /*groupId*/, const std::string& /*userId*/) {}

    /// friend uid list (synced with get_friend_list; empty = unknown). Default empty.
    virtual std::vector<std::string> getFriendList() const { return {}; }

    /// delete a friend (NapCat delete_friend). Default no-op.
    virtual void deleteFriend(const std::string& /*userId*/) {}
    /// Ask the platform to refresh the joined-group list (async). Default no-op.
    virtual void refreshGroupList() {}

    /// Cached member count for a joined group (from the group list). Default 0.
    virtual int getGroupMemberCount(const std::string& /*groupId*/) const { return 0; }

    /// The bot's own role in a group: "owner" | "admin" | "member" | "". Default "".
    virtual std::string getSelfRole(const std::string& /*groupId*/) const { return ""; }
    /// Ask the platform for ONLY the bot's role in a group (cheap; no full member list).
    virtual void refreshSelfRole(const std::string& /*groupId*/) {}
    /// Ask the platform to refresh a group's member list + the bot's role (async).
    virtual void refreshMembers(const std::string& /*groupId*/) {}
    /// Ask the platform for ONE member's role (owner/admin/member) when a
    /// message did not carry it. Async; default no-op.
    virtual void refreshMemberRole(const std::string& /*groupId*/, const std::string& /*userId*/) {}
    /// 消息没有带来可信的发送者身份时，能否现在就查询这一名成员。刚查过或离线时返回 false。
    virtual bool canQueryMemberRole(const std::string& /*groupId*/, const std::string& /*userId*/) const { return false; }
    /// 记下经 invokeAction 查到的成员身份。
    virtual void observeMemberRole(const std::string& /*groupId*/, const std::string& /*userId*/,
                                   const std::string& /*role*/) {}
    /// Cached member list of a group (platform-native objects). Default empty array.
    virtual json getMembers(const std::string& /*groupId*/) const { return json::array(); }

    /// 同步调用平台 API 并等待响应（群文件列表/下载链等请求-响应式接口）。
    /// 阻塞至响应或超时（返回 null）。⚠️ 不得在适配器接收线程上调用（会死锁），
    /// 供 WebUI 的 drogon 处理线程使用。默认不支持。
    virtual json invokeAction(const std::string& /*action*/, const json& /*params*/,
                              int /*timeoutMs*/ = 8000) { return json(); }

    /// 异步平台操作。HTTP 型适配器可覆盖此接口，避免在 Web 事件循环中阻塞等待。
    using ActionCallback = std::function<void(json)>;
    virtual void invokeActionAsync(const std::string& action, const json& params, ActionCallback cb) {
        cb(invokeAction(action, params));
    }

    /// Send a plain text message to a group/user from the web admin. Default no-op.
    virtual void sendGroupMessage(const std::string& /*groupId*/, const std::string& /*text*/) {}
    virtual void sendGroupMessageFormatted(const std::string& groupId, const std::string& text,
                                           ContentFormat /*format*/) {
        sendGroupMessage(groupId, text);
    }

    /// Send a group message whose text may contain platform codes (CQ codes like
    /// [CQ:at,qq=..] / [CQ:image,..]) that the platform should parse. Default
    /// falls back to plain send. Default routes to sendGroupMessage.
    virtual void sendGroupMessageCQ(const std::string& groupId, const std::string& cqText) {
        sendGroupMessage(groupId, cqText);
    }

    /// Send a private message to a user. Default no-op.
    virtual void sendPrivateMessage(const std::string& /*userId*/, const std::string& /*text*/) {}
    virtual void sendPrivateMessageFormatted(const std::string& userId, const std::string& text,
                                             ContentFormat /*format*/) {
        sendPrivateMessage(userId, text);
    }

    /// Send a "merged forward" (合并转发/聊天记录) to a group: each entry in @p nodes
    /// becomes one chat bubble inside a single forwarded record. Returns true if it
    /// was sent as a real forward; false if the platform doesn't support it (the
    /// caller should then fall back to plain segmented messages). Default: unsupported.
    virtual bool sendGroupForwardMsg(const std::string& /*groupId*/,
                                     const std::vector<std::string>& /*nodes*/) { return false; }
    virtual bool sendGroupForwardMsgFormatted(const std::string& groupId,
                                              const std::vector<std::string>& nodes,
                                              ContentFormat /*format*/) {
        return sendGroupForwardMsg(groupId, nodes);
    }

    /// Upload a file to a group's files (.log end → txt). @p content is the raw
    /// file bytes (so the platform client needn't share a filesystem with us —
    /// remote/containered OneBot can't stat our local path); @p localPath is an
    /// optional on-disk copy for impls that require a path. Default no-op.
    virtual void uploadGroupFile(const std::string& /*groupId*/, const std::string& /*name*/,
                                 const std::string& /*content*/, const std::string& /*localPath*/ = "") {}

    /// 平台能力声明：上层功能（好友清理/群管按钮/戳一戳/合并转发/群文件等）
    /// 一律按能力位开关，禁止用 platform 字符串猜。缺省全 false，各适配器如实申报。
    /// keys: friends / friend_delete / kick / ban(禁言) / poke / forward(合并转发) / group_file /
    ///       group_card(名片) / member_list / group_leave
    virtual json capabilities() const {
        return {
            {"friends", false}, {"friend_delete", false}, {"kick", false}, {"ban", false}, {"poke", false},
            {"forward", false}, {"group_file", false}, {"group_card", false},
            {"member_list", false}, {"group_leave", false},
        };
    }

    /// Get status info for WebUI
    virtual json getStatus() const {
        return {
            {"id", id()},
            {"name", name()},
            {"platform", platform()},
            {"version", version()},
            {"connected", isConnected()},
            {"loginId", getLoginId()},
            {"loginName", getLoginName()}
        };
    }

private:
    mutable std::mutex nameMutex_;
    std::string displayName_;
    std::string loginDisplayName_;
    static std::string trimName(const std::string& s) {
        const auto start = s.find_first_not_of(" \t\r\n");
        return start == std::string::npos ? std::string() : s.substr(start, s.find_last_not_of(" \t\r\n") - start + 1);
    }
    inline static std::atomic<int> presentationStyle_{static_cast<int>(PresentationStyle::kTraditional)};
    std::atomic<int> messageFormatOverride_{-1};
};

using AdapterPtr = std::shared_ptr<IAdapter>;

} // namespace dice
